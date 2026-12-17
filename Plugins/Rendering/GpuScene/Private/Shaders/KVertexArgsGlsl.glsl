#version 450
// UE 5.6 NaniteClusterCulling.usf:906-950. Never publish partial coverage.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(local_size_x=1) in;
void main() {
    uint count=vfQueue[0];
    uint overflow=count-min(count,vfWork.Capacity);
    uint valid=(overflow==0u && vfQueue[3]==0u)?count:0u;
    vfQueue[1]=valid;
    vfQueue[2]=overflow;
    vfQueue[5]=VF_VERSION;
    vfQueue[6]=vfWork.View;
    vfQueue[7]=vfWork.Capacity;
    vfQueue[8]=vfWork.SceneLo;
    vfQueue[9]=vfWork.SceneHi;
    vfQueue[10]=vfWork.GeometryLo;
    vfQueue[11]=vfWork.GeometryHi;
    vfQueue[12]=vfWork.TextureLo;
    vfQueue[13]=vfWork.TextureHi;
    uvec3 size=vfDispatchSize(valid);
    vfArgs[0]=size.x;
    vfArgs[1]=size.y;
    vfArgs[2]=size.z;
}
