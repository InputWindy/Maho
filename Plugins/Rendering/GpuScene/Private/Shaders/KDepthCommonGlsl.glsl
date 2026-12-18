#version 450
// Shared hardware and programmable coverage ABI. NaniteRasterizer.usf:
// 2575-2623. Quantization, per-instance parity and binding identity come
// from the same vertex factory as the position and full consumers.
uint drOpen(uvec2 triangle,out VfCluster c,out VfFace t) {
    // DepthPrepare validated counts and all three snapshot identities.
    if (triangle.x>=vfQueue[1]) return 10u;
    VfTask task=vfTask(triangle.x);
    uint error=vfOpen(task,vfDisplay(),vfInstallation(),c);
    return error!=0u?error:vfTriangle(c,triangle.y,t);
}

// DoubleFloat.ush:505-516 separates linear terms from translation.
// Make both reductions explicit: a matrix instruction leaves the sum
// order to the backend. Round (x+y)+z identically at every call site.
// The surface path also needs the rounded terms to recover residuals.
// No residual or change in arithmetic feeds depth, coverage or routing.
struct DrTerms {
    vec3 x;
    vec3 y;
    vec3 z;
    vec3 xy;
};

struct DrProjection {
    DrTerms model;
    DrTerms camera;
    vec3 displacement;
    vec3 relative;
    vec3 point;
};

vec3 drLinear(mat3 m,vec3 v,out DrTerms terms) {
    precise vec3 x=m[0]*v.xxx;
    precise vec3 y=m[1]*v.yyy;
    precise vec3 z=m[2]*v.zzz;
    precise vec3 xy=x+y;
    precise vec3 xyz=xy+z;
    terms=DrTerms(x,y,z,xy);
    return xyz;
}

// Same camera-relative transform as ViewCulling. ScaleY includes Vulkan's
// Y inversion. DepthA and DepthB are FMat4::Perspective coefficients.
vec4 drProject(VcTransform t,vec3 point,out DrProjection projection) {
    precise vec3 displacement=drLinear(t.axes,point,projection.model);
    precise vec3 relative=displacement+t.translation;
    precise vec3 p=drLinear(vcView(),relative,projection.camera);
    projection.displacement=displacement;
    projection.relative=relative;
    projection.point=p;
    precise vec2 xy=p.xy*vec2(vfWork.ScaleX,vfWork.ScaleY);
    precise float scaled=p.z*vfWork.DepthA;
    precise float z=vfWork.DepthB-scaled;
    return vec4(xy,z,p.z);
}

bool drClip(VfCluster c,uint vertex,out vec4 clip) {
    uvec3 bits;
    if (!geoPosition(c.mesh,vertex,bits)) return false;
    DrProjection projection;
    clip=drProject(vcTransform(c.scene),uintBitsToFloat(bits),projection);
    return !any(isnan(clip)) && !any(isinf(clip));
}

// Workgroup-shared variants. The software rasterizer resolves the cluster
// transform and view once, then projects every unique vertex with the same
// operation order as the single-invocation helpers above.
vec4 drProject(VcTransform t,mat3 view,vec3 point,out DrProjection projection) {
    precise vec3 displacement=drLinear(t.axes,point,projection.model);
    precise vec3 relative=displacement+t.translation;
    precise vec3 p=drLinear(view,relative,projection.camera);
    projection.displacement=displacement;
    projection.relative=relative;
    projection.point=p;
    precise vec2 xy=p.xy*vec2(vfWork.ScaleX,vfWork.ScaleY);
    precise float scaled=p.z*vfWork.DepthA;
    precise float z=vfWork.DepthB-scaled;
    return vec4(xy,z,p.z);
}

bool drClip(VfCluster c,VcTransform t,mat3 view,uint vertex,out vec4 clip) {
    uvec3 bits;
    if (!geoPosition(c.mesh,vertex,bits)) return false;
    DrProjection projection;
    clip=drProject(t,view,uintBitsToFloat(bits),projection);
    return !any(isnan(clip)) && !any(isinf(clip));
}
