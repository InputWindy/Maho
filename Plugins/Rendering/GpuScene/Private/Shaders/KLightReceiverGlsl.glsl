#version 450
// SceneView.cpp:480-546 and Common.ush:1378-1382. A covered depth of
// zero is the finite far plane. The raster projection already flips Y.
// Center the integer pixel coordinates before conversion so that narrow
// and odd views, including the exact axis pixel, do not lose low bits.
bool lgReceiver(uvec2 pixel,out vec3 point,out DrVisibility hit) {
    if (any(greaterThanEqual(pixel,lgSize()))) return false;
    uint a=DR_HEADER+2u*(pixel.y*lgWork.Width+pixel.x);
    uvec2 words=uvec2(drSource[a],drSource[a+1u]);
    if (words==uvec2(0u)) return false;
    hit=drDecode(words);
    if (hit.rank>=drSource[10] || words.y>floatBitsToUint(1.0)) { lgFault(16u); return false; }
    vec3 p=drReceiver(pixel,lgSize(),hit.depth,lgWork.DepthA,lgWork.DepthB,
                      vec2(lgWork.ScaleX,lgWork.ScaleY),lgBasis(),lgJitterPixels());
    if (!lgFinite(p)) { lgFault(16u); return false; }
    point=p;
    return true;
}
