#version 450
// Shared final-pixel flag packing for the inspection resolve, the
// production geometry kernel and the inspection consumer verification.
uint srFlags(bool front,GsInstance instance,GsRaster raster,uint valid) {
    return 1u|(front?2u:0u)|(raster.blendModeType==1u?4u:0u)|
        ((instance.flags&GS_MIRRORED)!=0u?8u:0u)|((valid&4u)<<2u)|((valid&3u)<<5u);
}

uint srBytes(uvec3 v,uint high) {
    return v.x|(v.y<<8u)|(v.z<<16u)|(high<<24u);
}
