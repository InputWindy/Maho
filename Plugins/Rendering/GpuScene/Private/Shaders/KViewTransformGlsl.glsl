#version 450
// UE 5.6 Shaders/Private/Nanite/NaniteHZBCull.ush:444-540.
// Column vectors, positive forward depth, perspective, finite reverse Z.
// Camera translation happens once, before the two linear transforms.
struct VcTransform {
    mat3 axes;
    vec3 translation;
};

VcTransform vcRows(vec4 x,vec4 y,vec4 z) {
    vec3 eye=vec3(vfWork.EyeX,vfWork.EyeY,vfWork.EyeZ);
    return VcTransform(transpose(mat3(x.xyz,y.xyz,z.xyz)),vec3(x.w,y.w,z.w)-eye);
}

VcTransform vcTransform(GsInstance i) {
    return vcRows(gsRow(i,0u),gsRow(i,1u),gsRow(i,2u));
}

mat3 vcView() {
    return transpose(mat3(vec3(vfWork.RightX,vfWork.RightY,vfWork.RightZ),
                          vec3(vfWork.UpX,vfWork.UpY,vfWork.UpZ),
                          vec3(vfWork.ForwardX,vfWork.ForwardY,vfWork.ForwardZ)));
}

vec3 vcVector(uint p) {
    return uintBitsToFloat(uvec3(gDirectory[p],gDirectory[p+1u],gDirectory[p+2u]));
}

mat3 vcAbs(mat3 m) { return mat3(abs(m[0]),abs(m[1]),abs(m[2])); }

vec3 vcEnvelope(mat3 view,VcTransform t,vec3 lo,vec3 hi) {
    return vcAbs(view)*(vcAbs(t.axes)*max(abs(lo),abs(hi))+abs(t.translation));
}
