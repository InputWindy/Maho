#version 450
// UE 5.6.1 VirtualShadowMapPageMarking.usf:55-68,70-142,673-744.
// Request the receiving page at the screen-footprint mip plus the two
// diagonal 0.05-page dilation neighbours and every coarser ancestor.
void main() {
    uint pixel=vlThread();
    if (pixel>=lgWork.Width*lgWork.Height || !shStorage()) return;
    if (vlMeta[1]!=0u || vlMeta[4]==0u) return;
    vec3 point;
    vec3 normal;
    if (!vlReceiverBase(pixel,point,normal)) {
        // A requested pixel without a finite surface normal cannot be served.
        uint request=shRequest(pixel);
        for (uint word=0u;word<shWords();++word)
            if (shBuffer[request+word]!=0u) { vlFault(VL_FAULT_RECEIVER); return; }
        return;
    }
    uint request=shRequest(pixel);
    uint lights=vlMeta[4];
    for (uint li=0u;li<lights;++li) {
        uint lb=vlLightBase(li);
        uint type=vlMeta[lb+1u];
        uint slot=vlMeta[lb+2u];
        if ((shBuffer[request+(slot>>5u)]&(1u<<(slot&31u)))==0u) continue;
        uint firstFace=vlMeta[lb+3u];
        uint faceCount=vlMeta[lb+4u];
        vec3 lightPos=vlVector(lb+5u);
        vec3 relBase=point-lightPos;
        float distance=vlLengthSafe(relBase);
        float radius=uintBitsToFloat(vlMeta[lb+11u]);
        if (!(distance>0.0) || isinf(distance) || !(distance<=radius)) continue;
        float tanHalf=uintBitsToFloat(vlMeta[lb+13u]);
        vec3 biased=vlApplyNormalBias(point,normal,relBase,tanHalf);
        vec3 rel=biased-lightPos;
        uint face=firstFace;
        if (type==1u) face+=vlCubeFace(rel);
        else if (faceCount==0u) continue;
        VlFace f;
        if (!vlLoadFace(face,f)) { vlFault(VL_FAULT_PROJECT); continue; }
        float z=dot(rel,f.W);
        if (!(z>=f.NearZ && z<=f.FarZ)) continue;
        if (type==2u) {
            float lengthSafe=vlLengthSafe(rel);
            if (!(lengthSafe>0.0) || isinf(lengthSafe)) continue;
            if (dot(rel/lengthSafe,f.W)<f.CosOuter) continue;
        }
        uint mip=vlMipFor(point,rel,z,f.TanHalf);
        float projectedZ;
        vec2 uv;
        if (!vlProject(f,rel,mip,projectedZ,uv)) continue;
        float resolution=float(vlMipRes(mip));
        if (any(lessThan(uv,vec2(0.0))) || any(greaterThanEqual(uv,vec2(resolution)))) continue;
        uint dim=vlMipDim(mip);
        vec2 address=uv/float(VL_PAGE);
        uvec2 page=uvec2(address);
        if (page.x>=dim || page.y>=dim) continue;
        vlRequestPage(face,mip,page);
        // UE PageDilationBorderSizeLocal = 0.05, measured in page fractions.
        // The two opposite diagonal corners are selected from the lane.
        uint lane=gl_LocalInvocationID.x;
        vec2 border=0.05*vec2((lane&1u)!=0u?1.0:-1.0,(lane&2u)!=0u?1.0:-1.0);
        for (int signIndex=-1;signIndex<=1;signIndex+=2) {
            vec2 other=clamp(address+float(signIndex)*border,vec2(0.0),vec2(float(dim-1u)));
            uvec2 otherPage=uvec2(other);
            if (otherPage!=page) vlRequestPage(face,mip,otherPage);
        }
    }
}
