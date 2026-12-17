#version 450
// VirtualShadowMapClipmap.cpp:29-34,160-165,198-239,342-388.
// Derive finite reverse-Z near distance from the camera's published
// projection. Levels are measured in metres, independent of UE units.
bool vsInputs() {
    return shStorage() && shBuffer[0]==1u && shBuffer[1]==lgWork.View &&
        shBuffer[2]==lgWork.Width && shBuffer[3]==lgWork.Height &&
        shBuffer[4]==lgWork.SceneLo && shBuffer[5]==lgWork.SceneHi &&
        shBuffer[6]==lgWork.GeometryLo && shBuffer[7]==lgWork.GeometryHi &&
        shBuffer[8]==lgWork.TextureLo && shBuffer[9]==lgWork.TextureHi &&
        shBuffer[10]==lgWork.RevisionLo && shBuffer[11]==lgWork.RevisionHi &&
        shBuffer[12]==lgWork.HighWater && shBuffer[13]==lgWork.Live &&
        shBuffer[14]==lgWork.TileCapacity && shBuffer[15]==0u;
}
void vsStoreAxis(uint axis,vec3 value) {
    for (uint k=0u;k<3u;++k) vMeta[24u+axis*3u+k]=floatBitsToUint(value[k]);
}

void main() {
    if (gl_LocalInvocationID.x!=0u) return;
    uint words=uint(vMeta.length()),depthWords=uint(vDepth.length());
    if (words<VS_TASKS || (words-VS_TASKS)%5u!=0u || depthWords<VS_AREA ||
        depthWords%VS_AREA!=0u || depthWords/VS_AREA>VS_INDEX+1u || !vsInputs()) {
        vsFault(1u);
        return;
    }
    vMeta[0]=1u;
    vMeta[2]=depthWords/VS_AREA;
    vMeta[3]=(words-VS_TASKS)/5u;
    uint light=0u;
    for (uint slot=0u;slot<lgWork.HighWater;++slot) {
        uint row=shLight(slot);
        if ((shBuffer[row]&3u)!=3u || shBuffer[row+1u]==4u) continue;
        if (light!=0u || shBuffer[row+1u]!=0u || shBuffer[row+11u]!=slot) {
            vsFault(2u);
            return;
        }
        light=slot+1u;
    }
    if (light==0u) return;
    vec3 w=vsVector(shLight(light-1u)+8u);
    if (!vsFinite(w) || !(dot(w,w)>0.0)) { vsFault(2u); return; }
    w=normalize(w);
    vec3 a=abs(w);
    vec3 helper=a.x<=min(a.y,a.z)?vec3(1,0,0):(a.y<=a.z?vec3(0,1,0):vec3(0,0,1));
    vec3 u=normalize(cross(helper,w)),v=cross(w,u);
    vsStoreAxis(0u,u);
    vsStoreAxis(1u,v);
    vsStoreAxis(2u,w);

    float nearZ=lgWork.DepthB/(1.0+lgWork.DepthA);
    float ratio=0.5*float(VS_TEXELS)/(lgWork.ScaleX*float(lgWork.Width));
    float quality=-0.5+uintBitsToFloat(vMeta[36]);
    if (!(nearZ>0.0 && ratio>0.0) || !vsFinite(vec3(nearZ,ratio,quality))) { vsFault(4u); return; }
    float bias=max(0.0,quality+log2(ratio));
    float first=floor(log2(nearZ)+bias);
    // Require normal, finite power-of-two scales and radii for every
    // represented level. Never convert an out-of-domain float to int.
    if (!(first>=-116.0 && first<=95.0)) { vsFault(4u); return; }
    vMeta[33]=uint(int(first));
    vMeta[34]=floatBitsToUint(bias);
    vec3 eye=vec3(lgWork.EyeX,lgWork.EyeY,lgWork.EyeZ);
    precise vec2 center=vec2(dot(eye,u),dot(eye,v));
    vec2 previous=vec2(0.0);
    for (uint level=0u;level<VS_LEVELS;++level) {
        uint base=vsLevel(level);
        float inverseRadius=exp2(-first-1.0-float(level));
        precise vec2 q=center*inverseRadius;
        vec2 grid=roundEven(q);
        precise vec2 origin=(vec2(2.0)+(q-grid))*float(VS_TEXELS/4u);
        if (!vsFinite(vec3(origin,inverseRadius))) { vsFault(4u); return; }
        vMeta[base]=floatBitsToUint(inverseRadius*float(VS_TEXELS/4u));
        vMeta[base+1u]=floatBitsToUint(origin.x);
        vMeta[base+2u]=floatBitsToUint(origin.y);
        vMeta[base+3u]=VS_DIM;
        vMeta[base+4u]=VS_DIM;
        if (level!=0u) {
            // Integer parent transform using only adjacent centres.
            // Avoid both large absolute addresses and long integer shifts.
            vec2 delta=previous-2.0*grid;
            if (any(greaterThan(abs(delta),vec2(1.0)))) { vsFault(4u); return; }
            uvec2 offset=uvec2((vec2(2.0)+delta)*float(VS_DIM/8u));
            uint child=vsLevel(level-1u);
            vMeta[child+7u]=offset.x;
            vMeta[child+8u]=offset.y;
        }
        previous=grid;
    }
    vMeta[4]=light;
}
