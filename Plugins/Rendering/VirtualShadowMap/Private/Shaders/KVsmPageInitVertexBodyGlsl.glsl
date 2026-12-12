
// The per-PAGE initialisation vertex stage: ONE triangle that covers the page's viewport, no vertex buffer,
// no push constant, no page-table lookup.
//
// WHY IT EXISTS. The physical pool used to be cleared as a WHOLE once per frame
// (`RecordPhysicalPoolClear` -> the pool's colour attachment cleared to `0`, i.e. the far plane under
// Reverse-Z). That clear and the page CACHE cannot both be right: the clear destroys the depth of every page,
// while the cache answers "this page is `Static`, no re-render needed" for every page it kept, so those pages
// came back BLANK for the rest of the run -- and WHICH pages had already been promoted to `Static` depends on
// how many frames had been rendered, i.e. on the frame budget. That is precisely the "same sun, 0.27 % vs
// 43.72 % shadow" flip the acceptance measures.
//
// UE does not clear the pool: the pages it is about to rasterise are initialised to the far plane
// (`VirtualShadowMapPhysicalPageManagement.usf`'s page init) and every other page keeps its previous content,
// which is what makes the page cache worth having. This stage is that per-page init for Maho's
// colour-target page raster: the fragment stage it is paired with (`KVsmPageRasterFragmentBodyGlsl.glsl`)
// writes `floatBitsToUint(gl_FragCoord.z)`, so a full-page triangle at `z = 0` writes the far plane into the
// page's colour texels.
//
// THE DEPTH ATTACHMENT MUST BE RESET HERE TOO, and that is a PIPELINE property, not this shader's: the
// `VSM.PageInit` pipeline therefore runs with the depth test ENABLED and `CompareOp::Always`, because Vulkan
// disables depth writes whenever `depthTestEnable` is `VK_FALSE`. A colour-only init leaves the previous
// frame's nearest occluder in the attachment, every later caster then fails `Greater`, and the page reads
// "far" forever (fully lit) -- `VsmMath.h` section 3c-2 models that contract and the
// `Vsm.SamplingDepthSpaceContract` case locks it.
//
// `gl_Position = (corner * 2 - 1, 0, 1)` for `gl_VertexIndex` 0, 1, 2 gives `(-1,-1)`, `(3,-1)`, `(-1,3)`: the
// standard oversized triangle, clipped to the page's viewport/scissor by the rasteriser.
void main()
{
  vec2 Corner = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
  gl_Position = vec4((Corner * 2.0) - 1.0, 0.0, 1.0);
}
