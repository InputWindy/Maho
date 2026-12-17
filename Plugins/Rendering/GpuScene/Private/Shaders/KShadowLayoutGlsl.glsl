#version 450
// Lighting and ray traversal share a submission-local buffer. One bit
// per light slot removes all tile-list ordering and capacity assumptions.
//@MAHO_UBO_BLOCK@
const uint SH_HEADER=32u;
const uint SH_WITNESSES=1024u;
const uint SH_SAMPLE=32u;

uint shWords() { return (lgWork.HighWater+31u)>>5u; }
uint shLight(uint slot) {
    return SH_HEADER+(lgWork.Inspect!=0u?SH_WITNESSES*SH_SAMPLE:0u)+slot*12u;
}
uint shPixel(uint pixel) { return shLight(lgWork.HighWater)+pixel*(12u+2u*shWords()); }

bool shStorage() {
    uint size=uint(shBuffer.length());
    if (lgWork.HighWater>size/12u) return false;
    uint base=shLight(lgWork.HighWater);
    return base<=size && lgWork.Width*lgWork.Height<=(size-base)/(12u+2u*shWords());
}
