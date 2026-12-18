#version 450
// Shared surface arithmetic. Inspection writes the complete 128-word
// witness; production keeps only the fields its texture consumer reads.
vec3 srInterpolate(vec3 a,vec3 b,vec3 c,vec3 weights) {
    precise vec3 value=a+((b-a)*weights.y+(c-a)*weights.z);
    return value;
}

// NaniteAttributeDecode.ush:787-815. The original UV0 and local edges
// define the cotangent frame, even when the sampled UV has been tiled.
// A zero Jacobian cannot supply a handed frame. Do not invent an axis.
bool srDerivedTangent(GsInstance instance,vec3 points[3],vec2 uv[3],vec3 normal,out vec4 tangent) {
    tangent=vec4(0.0);
    vec2 a=uv[1]-uv[0],b=uv[2]-uv[0];
    precise float determinantUv=a.x*b.y-a.y*b.x;
    if (determinantUv==0.0 || isinf(determinantUv) || isnan(determinantUv)) return false;
    // Pull the interpolated world co-normal back to local space.
    vec3 n;
    if (!vfUnit(transpose(vcTransform(instance).axes)*normal,n)) return false;
    vec3 p=cross(n,points[2]-points[0]),q=cross(points[1]-points[0],n);
    vec3 u,v;
    if (!vfUnit(p*a.x+q*b.x,u) || !vfUnit(p*a.y+q*b.y,v)) return false;
    float signValue=sign(dot(v,cross(n,u)));
    return vfAxisTangent(instance,vec4(u,signValue),normal,tangent);
}
