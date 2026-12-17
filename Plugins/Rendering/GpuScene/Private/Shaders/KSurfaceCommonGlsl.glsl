#version 450
// A surface is valid for exactly one published view, task queue, scene,
// installation and mapping. Never resolve an old winner against a new LOD.
//@MAHO_UBO_BLOCK@
layout(local_size_x=64) in;
const uint SR_VERSION=1u;
const uint SR_HEADER=32u;
const uint SR_ROW=128u;
const uint SR_SAMPLE=320u;
const uint SR_PIXEL=8u;
const uint SR_ERROR=0x80000000u;

bool srPublication() {
    uint pixels=vfWork.Width*vfWork.Height;
    return drSource[0]==DR_VERSION && drSource[1]==vfWork.View &&
        drSource[2]==vfWork.Width && drSource[3]==vfWork.Height && drSource[13]==0u &&
        uvec2(drSource[4],drSource[5])==vfDisplay() &&
        uvec2(drSource[6],drSource[7])==vfInstallation() &&
        uvec2(drSource[8],drSource[9])==vfMapping() &&
        vfQueue[7]==vfWork.Capacity && vfQueue[1]==drSource[10] &&
        vfWork.Capacity<=DR_MAX_COUNT && vfWork.Phase<pixels &&
        vfWork.Count<=pixels-vfWork.Phase &&
        drAfterTables(pixels,vfWork.Capacity)<=uint(drSource.length());
}

uvec2 srWinner(uint pixel) {
    uint a=DR_HEADER+2u*pixel;
    return uvec2(drSource[a],drSource[a+1u]);
}

uint srFlags(bool front,GsInstance instance,GsRaster raster,uint valid) {
    return 1u|(front?2u:0u)|(raster.blendModeType==1u?4u:0u)|
        ((instance.flags&GS_MIRRORED)!=0u?8u:0u)|((valid&4u)<<2u)|((valid&3u)<<5u);
}

uint srBytes(uvec3 v,uint high) {
    return v.x|(v.y<<8u)|(v.z<<16u)|(high<<24u);
}
