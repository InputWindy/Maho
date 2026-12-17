#version 450
// UE 5.6.1 NaniteWritePixel.ush:11-35,79-95 and NaniteDataDecode.ush:
// 813-847. One rank per original task, then 7 face bits and actual front
// sense. A zero payload denotes no coverage even on the finite far plane.
const uint DR_VERSION=2u;
const uint DR_HEADER=32u;
const uint DR_MAX_COUNT=0xffffffu;

uint drRankTable(uint pixels) { return DR_HEADER+2u*pixels; }
uint drTaskTable(uint pixels,uint capacity) { return drRankTable(pixels)+capacity; }
uint drAfterTables(uint pixels,uint capacity) { return drTaskTable(pixels,capacity)+capacity; }
uint drPayload(uint rank,uint face,bool front) {
    return ((rank+1u)<<8u)|(face<<1u)|uint(front);
}

struct DrVisibility {
    uint rank;
    uint face;
    bool front;
    float depth;
};

// The two words may be read separately only after both producers finish.
// Zero high word is legal for both background and finite far coverage.
DrVisibility drDecode(uvec2 words) {
    return DrVisibility((words.x>>8u)-1u,(words.x>>1u)&127u,(words.x&1u)!=0u,uintBitsToFloat(words.y));
}
