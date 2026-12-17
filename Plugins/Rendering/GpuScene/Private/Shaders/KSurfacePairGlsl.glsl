#version 450
// UE 5.6.1 DoubleFloatOperations.ush:46-59,269-280. Preserve the
// low limb across cancellation in both projection and lighting.
struct SurfacePair {
    vec3 hi;
    vec3 lo;
};

vec3 surfaceSumError(vec3 x,vec3 y,vec3 sum) {
    precise vec3 v=sum-x;
    precise vec3 q=sum-v;
    precise vec3 r=x-q;
    precise vec3 t=y-v;
    precise vec3 error=r+t;
    return error;
}

SurfacePair surfacePair(vec3 x,vec3 y) {
    precise vec3 sum=x+y;
    return SurfacePair(sum,surfaceSumError(x,y,sum));
}

SurfacePair surfaceSubtract(SurfacePair x,SurfacePair y) {
    SurfacePair sum=surfacePair(x.hi,-y.hi);
    precise vec3 correction=sum.lo+(x.lo-y.lo);
    return surfacePair(sum.hi,correction);
}
