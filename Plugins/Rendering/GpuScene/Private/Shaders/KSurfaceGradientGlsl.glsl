#version 450
// Barycentrics.ush:28-69, NaniteVertexFactory.ush:912-960. Homogeneous
// expansion from docs/ue_distill/RenderSurfaceResolve.md, in original
// corner order. Multiply all three edge functions by the same w0*w1*w2
// to avoid division at an eye-plane vertex. Evaluate around this sample,
// not the screen origin, to retain precision on small triangles.
struct SurfaceWeights {
    vec3 b;
    vec3 dx;
    vec3 dy;
};

// UE 5.6.1 DoubleFloatOperations.ush:46-59,269-280,287-314.
// Retain TwoSum / TwoProduct residuals of *the raster projection*.
// Merely widening the final rounded clip coordinates loses the width
// of a long, thin triangle before the edge functions are even formed.
SurfacePair surfaceProduct(SurfacePair x,SurfacePair y) {
    precise vec3 p=x.hi*y.hi;
    precise vec3 r=fma(x.hi,y.hi,-p);
    precise vec3 correction=fma(x.lo,y.hi,x.hi*y.lo)+r;
    return surfacePair(p,correction);
}

vec3 surfaceLinearError(mat3 m,vec3 v,DrTerms terms,vec3 value) {
    precise vec3 x=fma(m[0],v.xxx,-terms.x);
    precise vec3 y=fma(m[1],v.yyy,-terms.y);
    precise vec3 z=fma(m[2],v.zzz,-terms.z);
    precise vec3 xy=(x+y)+surfaceSumError(terms.x,terms.y,terms.xy);
    precise vec3 error=(xy+z)+surfaceSumError(terms.xy,terms.z,value);
    return error;
}

SurfacePair surfaceProject(VcTransform t,vec3 translationError,vec3 local) {
    DrProjection p;
    // The residual compensates the unjittered raster projection; the
    // sub-pixel offset moves the sample point instead (surfaceGradient).
    vec3 clip=drProjectNoJitter(t,local,p).xyw;
    precise vec3 relativeError=surfaceLinearError(t.axes,local,p.model,p.displacement)
                              +translationError+surfaceSumError(p.displacement,t.translation,p.relative);
    mat3 view=vcView();
    DrTerms residualTerms;
    precise vec3 pointError=surfaceLinearError(view,p.relative,p.camera,p.point)
                           +drLinear(view,relativeError,residualTerms);
    vec3 scale=vec3(vfWork.ScaleX,vfWork.ScaleY,1.0);
    precise vec3 clipError=fma(p.point,scale,-clip)+pointError*scale;
    return surfacePair(clip,clipError);
}

// Cross product retaining cancellation in the three signed minors.
SurfacePair surfaceMinor(SurfacePair x,SurfacePair y) {
    SurfacePair a=surfaceProduct(SurfacePair(x.hi.yzx,x.lo.yzx),SurfacePair(y.hi.zxy,y.lo.zxy));
    SurfacePair b=surfaceProduct(SurfacePair(x.hi.zxy,x.lo.zxy),SurfacePair(y.hi.yzx,y.lo.yzx));
    return surfaceSubtract(a,b);
}

SurfacePair surfaceSum(SurfacePair v) {
    SurfacePair xy=surfacePair(v.hi.xxx,v.hi.yyy);
    SurfacePair xyz=surfacePair(xy.hi,v.hi.zzz);
    precise vec3 low=(xy.lo+xyz.lo)+((v.lo.xxx+v.lo.yyy)+v.lo.zzz);
    return surfacePair(xyz.hi,low);
}

// DoubleFloatOperations.ush:419-433. Correct the quotient using the
// remainder of multiplying it back by the original two-limb denominator.
SurfacePair surfaceDivide(SurfacePair a,SurfacePair h) {
    precise vec3 q=a.hi/h.hi;
    SurfacePair p=surfaceProduct(h,SurfacePair(q,vec3(0.0)));
    precise vec3 low=((a.hi-p.hi)+(a.lo-p.lo))/h.hi;
    return surfacePair(q,low);
}

vec3 surfaceDerivative(SurfacePair dg,SurfacePair b,SurfacePair h) {
    SurfacePair residual=surfaceSubtract(dg,surfaceProduct(b,surfaceSum(dg)));
    precise vec3 slope=surfaceDivide(residual,h).hi*2.0;
    return slope;
}

bool surfaceGradient(GsInstance instance,vec3 local[3],vec2 center,out SurfaceWeights w) {
    VcTransform t=vcTransform(instance);
    vec3 translation=vec3(gsRow(instance,0u).w,gsRow(instance,1u).w,gsRow(instance,2u).w);
    vec3 eye=vec3(vfWork.EyeX,vfWork.EyeY,vfWork.EyeZ);
    vec3 translationError=surfaceSumError(translation,-eye,t.translation);
    SurfacePair clip[3];
    vec3 bound=vec3(0.0);
    for (int i=0;i<3;++i) {
        clip[i]=surfaceProject(t,translationError,local[i]);
        if (!vfFinite(clip[i].hi) || !vfFinite(clip[i].lo)) return false;
        bound=max(bound,abs(clip[i].hi));
    }
    float magnitude=max(max(bound.x,bound.y),bound.z);
    if (!(magnitude>0.0)) return false;
    int exponent;
    frexp(magnitude,exponent);
    SurfacePair x,y,z;
    for (int i=0;i<3;++i) {
        vec3 hi=ldexp(clip[i].hi,ivec3(-exponent));
        vec3 lo=ldexp(clip[i].lo,ivec3(-exponent));
        x.hi[i]=hi.x; x.lo[i]=lo.x;
        y.hi[i]=hi.y; y.lo[i]=lo.y;
        z.hi[i]=hi.z; z.lo[i]=lo.z;
    }
    // Clear both extent divisors before the quotient. The centered
    // coordinates (2*pixel+1-extent) are exact integers and d/dpixel
    // contributes a factor of two, including on odd and one-pixel axes.
    // The sample's unjittered NDC uses the pixel center minus the jitter,
    // exactly as the raster vertex adds +jitterNdc*w to its clip position.
    vec2 extent=vec2(drWidth(),drHeight());
    precise vec2 q;
    if (vfWork.PackedJitter!=0u) q=(center-unpackSnorm2x16(vfWork.PackedJitter))*2.0-extent;
    else q=center*2.0-extent;
    x=surfaceSubtract(surfaceProduct(x,SurfacePair(extent.xxx,vec3(0.0))),
                      surfaceProduct(z,SurfacePair(q.xxx,vec3(0.0))));
    y=surfaceSubtract(surfaceProduct(y,SurfacePair(extent.yyy,vec3(0.0))),
                      surfaceProduct(z,SurfacePair(q.yyy,vec3(0.0))));
    SurfacePair g=surfaceMinor(x,y);
    SurfacePair h=surfaceSum(g);
    if (h.hi.x==0.0) return false;
    SurfacePair b=surfaceDivide(g,h);
    w.b=b.hi;
    w.dx=surfaceDerivative(surfaceMinor(y,z),b,h);
    w.dy=surfaceDerivative(surfaceMinor(z,x),b,h);
    return vfFinite(w.b) && vfFinite(w.dx) && vfFinite(w.dy);
}

// Use the same two edges for the value and both derivatives. Only the
// value adds the origin, so constant attributes have zero derivatives.
float surfaceEdgeSum(float e1,float e2,vec3 weights) {
    precise float first=e1*weights.y;
    precise float second=e2*weights.z;
    precise float total=first+second;
    return total;
}

void surfaceUv(SurfaceWeights w,vec2 a[3],out vec2 uv,out vec2 dx,out vec2 dy) {
    for (uint i=0u;i<2u;++i) {
        precise float e1=a[1][i]-a[0][i];
        precise float e2=a[2][i]-a[0][i];
        precise float value=a[0][i]+surfaceEdgeSum(e1,e2,w.b);
        uv[i]=value;
        dx[i]=surfaceEdgeSum(e1,e2,w.dx);
        dy[i]=surfaceEdgeSum(e1,e2,w.dy);
    }
}
