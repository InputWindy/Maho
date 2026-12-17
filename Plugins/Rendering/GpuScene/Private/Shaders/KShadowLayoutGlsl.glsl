#version 450
// Lighting and ray traversal share a submission-local buffer. One bit
// per light slot records a request; each slot then receives a 16-bit
// linear occlusion value in [0,65535], two slots per word.
//@MAHO_UBO_BLOCK@
const uint SH_HEADER=32u;
const uint SH_WITNESSES=1024u;
const uint SH_SAMPLE=32u;
const uint SH_PIXEL=15u;

uint shWords() { return (lgWork.HighWater+31u)>>5u; }
uint shFactorWords() { return (lgWork.HighWater+1u)>>1u; }
uint shLight(uint slot) {
    return SH_HEADER+(lgWork.Inspect!=0u?SH_WITNESSES*SH_SAMPLE:0u)+slot*12u;
}
uint shPixel(uint pixel) {
    return shLight(lgWork.HighWater)+pixel*(SH_PIXEL+shWords()+shFactorWords());
}
uint shRequest(uint pixel) { return shPixel(pixel)+SH_PIXEL; }
uint shFactor(uint pixel) { return shRequest(pixel)+shWords(); }

bool shStorage() {
    uint size=uint(shBuffer.length());
    if (lgWork.HighWater>size/12u) return false;
    uint base=shLight(lgWork.HighWater);
    return base<=size && lgWork.Width*lgWork.Height<=(size-base)/(SH_PIXEL+shWords()+shFactorWords());
}
