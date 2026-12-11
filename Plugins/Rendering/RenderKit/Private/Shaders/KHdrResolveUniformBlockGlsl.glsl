
// The HDR resolve's uniform block (`HdrResolveBlock` / `uHdr`, 176 B, set 0 binding 0) is GENERATED:
// `Private/Shaders/Blocks/HdrResolve.block` is its only source of truth, and the marker below sits at
// the EXACT position the hand-written
// `layout(set = 0, binding = 0) uniform HdrResolveBlock { ... } uHdr;` declaration used to occupy.
//
// `SubstituteUboBlockMarker` (`RenderKitModule.cpp`) replaces it with `KHdrResolveBlockGlsl` while the
// module assembles the fragment source, so the offsets the fragment body reads and the offsets
// `FHdrResolveUniforms` uploads come from ONE std140 pass.
//@MAHO_UBO_BLOCK@