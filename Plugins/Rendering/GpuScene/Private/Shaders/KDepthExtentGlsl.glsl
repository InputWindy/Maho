#version 450
// DepthWork packs Width (low half) and Height (high half) into one word so
// the 128-byte block can carry PackedJitter. Record validates both <= 65535.
uint drWidth() { return vfWork.Extent&0xffffu; }
uint drHeight() { return vfWork.Extent>>16u; }
