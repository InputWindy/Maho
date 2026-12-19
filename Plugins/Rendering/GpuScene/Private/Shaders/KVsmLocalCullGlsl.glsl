#version 450
// UE 5.6.1 VirtualShadowMapCacheInvalidation / Nanite culling bounds.
// Visit every visible shadow caster, keep only materials that can rasterize
// into the shadow depth (blendModeType <= VF_MASKED), and emit one task per
// intersected active local face with the mip levels that still own dirty pages.
mat3 vlAbsMat(mat3 m) { return mat3(abs(m[0]),abs(m[1]),abs(m[2])); }
vec3 vlDirVec(uint p) {
    return uintBitsToFloat(uvec3(gDirectory[p],gDirectory[p+1u],gDirectory[p+2u]));
}
bool vlCullRoot(uint geometry,out vec3 lo,out vec3 hi) {
    uint tn=uint(gTable.length()),dn=uint(gDirectory.length());
    if (tn<8u || gTable[0]!=1u || gTable[3]>(tn-8u)/8u || geometry>=gTable[3]) return false;
    uint entry=8u+8u*geometry;
    uint d=gTable[entry+2u],words=gTable[entry+3u];
    if (words<28u || d>dn || words>dn-d) return false;
    uint sections=gDirectory[d+17u],rows=(words-28u)/20u;
    if (sections>rows || gDirectory[d+21u]>rows-sections) return false;
    uint end=d+words;
    uint clusters=d+28u+20u*sections;
    if (clusters>end) return false;
    uint groups=clusters+20u*gDirectory[d+21u];
    if (groups>end) return false;
    uint parts=groups+4u*gDirectory[d+22u];
    if (parts>end) return false;
    uint tree=parts+4u*gDirectory[d+23u];
    uint nodes=gDirectory[d+24u];
    if (nodes==0u || tree>end || nodes>(end-tree)/64u) return false;
    lo=vec3(0.0);
    hi=vec3(0.0);
    for (uint k=0u;k<4u;++k) {
        uint s=tree+16u*k;
        if (gDirectory[s+12u]==~0u && gDirectory[s+13u]==~0u) return k!=0u;
        vec3 a=vlDirVec(s),b=vlDirVec(s+4u);
        if (!vlFinite(a) || !vlFinite(b) || any(greaterThan(a,b))) return false;
        lo=k==0u?a:min(lo,a);
        hi=k==0u?b:max(hi,b);
    }
    return true;
}
bool vlHasOpaqueSection(GsInstance i) {
    for (uint s=0u;s<i.sections;++s) {
        // `i.slots` addresses the scene section-slot array (gsTable), not the
        // geometry patch table; gsSection verifies both against gsTable.
        uint original=gsTable[i.slots+s];
        GsSection section;
        if (!gsSection(i,s,original,section)) return false;
        if (gsRaster(section).blendModeType<=VF_MASKED) return true;
    }
    return false;
}
shared uint vlCullReady;
shared uint vlCullDynamic;
shared uint vlCullSlot;
shared uvec2 vlCullGeneration;
shared vec3 vlCullCenter;
shared vec3 vlCullExtent;
void main() {
    uint slot=vfWorkIndex();
    uint lane=gl_LocalInvocationID.x;
    // Scene slots are bounded by the scene publication, not by the light
    // table: lgWork.HighWater counts lights and would truncate the caster cut.
    if (slot>=gsTable[1]) return;
    if (lane==0u) {
        vlCullReady=0u;
        vlCullDynamic=0u;
        if (vlMeta[1]==0u && vlMeta[5]!=0u) {
            uvec4 id=gsIdentity(slot);
            bool caster=gsLive(id) && (id.z&(GS_VISIBLE|GS_SHADOW))==(GS_VISIBLE|GS_SHADOW);
            if (caster) {
                GsInstance instance;
                if (!gsInstance(slot,id,instance) || instance.slot!=slot ||
                    instance.generation!=id.xy || instance.updated==uvec2(0u) ||
                    instance.updated.y>lgWork.SceneHi ||
                    (instance.updated.y==lgWork.SceneHi && instance.updated.x>lgWork.SceneLo)) {
                    vlFault(VL_FAULT_TASKS);
                } else if (vlHasOpaqueSection(instance)) {
                    GeometryResource ref=GeometryResource(instance.geometry,instance.geometryGeneration,vfInstallation());
                    uint d,maps;
                    vec3 lo,hi;
                    if (geoResource(ref,d,maps) && vlCullRoot(instance.geometry,lo,hi)) {
                        VcTransform t=vcTransform(instance);
                        mat3 magnitude=vlAbsMat(t.axes);
                        vlCullCenter=t.axes*(lo*0.5+hi*0.5)+t.translation;
                        vlCullExtent=magnitude*(hi*0.5-lo*0.5);
                        vlCullSlot=slot;
                        vlCullGeneration=id.xy;
                        vlCullDynamic=(id.z&GS_DYNAMIC)!=0u?1u:0u;
                        vlCullReady=1u;
                    } else vlFault(VL_FAULT_TASKS);
                }
            }
        }
    }
    barrier();
    if (vlCullReady==0u) return;
    uint faceCount=vlMeta[5];
    const bool dynamic=vlCullDynamic!=0u;
    for (uint face=lane;face<faceCount;face+=gl_WorkGroupSize.x) {
        VlFace f;
        if (!vlLoadFace(face,f)) { vlFault(VL_FAULT_PROJECT); continue; }
        float uMin=1.0e30,uMax=-1.0e30,vMin=1.0e30,vMax=-1.0e30;
        float zMin=1.0e30,zMax=-1.0e30;
        for (uint k=0u;k<8u;++k) {
            vec3 corner=vec3((k&1u)!=0u?1.0:-1.0,(k&2u)!=0u?1.0:-1.0,
                (k&4u)!=0u?1.0:-1.0)*vlCullExtent;
            vec3 p=vlCullCenter+corner-f.LightPos;
            float u=dot(p,f.U),v=dot(p,f.V),z=dot(p,f.W);
            uMin=min(uMin,u); uMax=max(uMax,u);
            vMin=min(vMin,v); vMax=max(vMax,v);
            zMin=min(zMin,z); zMax=max(zMax,z);
        }
        if (zMax<f.NearZ || zMin>f.FarZ) continue;
        if (f.TanHalf*zMax-uMin<0.0) continue;
        if (f.TanHalf*zMax+uMax<0.0) continue;
        if (f.TanHalf*zMax-vMin<0.0) continue;
        if (f.TanHalf*zMax+vMax<0.0) continue;
        uint mask=0u;
        for (uint mip=0u;mip<VL_MIPS;++mip) {
            float resolution=float(vlMipRes(mip));
            float xMin=1.0e30,xMax=-1.0e30,yMin=1.0e30,yMax=-1.0e30;
            for (uint k=0u;k<8u;++k) {
                vec3 corner=vec3((k&1u)!=0u?1.0:-1.0,(k&2u)!=0u?1.0:-1.0,
                    (k&4u)!=0u?1.0:-1.0)*vlCullExtent;
                vec3 p=vlCullCenter+corner-f.LightPos;
                float z=max(dot(p,f.W),f.NearZ);
                precise float inv=0.5/(z*f.TanHalf);
                float x=(dot(p,f.U)*inv+0.5)*resolution;
                float y=(dot(p,f.V)*inv+0.5)*resolution;
                xMin=min(xMin,x); xMax=max(xMax,x);
                yMin=min(yMin,y); yMax=max(yMax,y);
            }
            if (xMax<0.0 || xMin>=resolution || yMax<0.0 || yMin>=resolution) continue;
            uint dim=vlMipDim(mip);
            float lowX=clamp(floor(xMin/float(VL_PAGE)),0.0,float(dim-1u));
            float highX=clamp(floor(xMax/float(VL_PAGE)),0.0,float(dim-1u));
            float lowY=clamp(floor(yMin/float(VL_PAGE)),0.0,float(dim-1u));
            float highY=clamp(floor(yMax/float(VL_PAGE)),0.0,float(dim-1u));
            bool dirty=false;
            for (uint py=uint(lowY);py<=uint(highY) && !dirty;++py) {
                for (uint px=uint(lowX);px<=uint(highX);++px) {
                    uint entry=vlMeta[vlAddress(face,mip,uvec2(px,py))];
                    if ((entry&VL_WRITE)==0u) continue;
                    if (dynamic ? (entry&VL_DIRTY_DYNAMIC)!=0u : (entry&VL_DIRTY_STATIC)!=0u) {
                        dirty=true;
                        break;
                    }
                }
            }
            if (dirty) mask|=1u<<mip;
        }
        if (mask!=0u) {
            uint n=atomicAdd(vlMeta[VL_HDR_TASKS],1u);
            if (n>=vlMeta[3]) { vlFault(VL_FAULT_TASKS); continue; }
            uint a=VL_TABLE_END+VL_TASKS*n;
            vlMeta[a]=vlCullSlot;
            vlMeta[a+1u]=vlCullGeneration.x;
            vlMeta[a+2u]=vlCullGeneration.y;
            vlMeta[a+3u]=face;
            vlMeta[a+4u]=mask;
        }
    }
}
