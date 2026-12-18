#version 450
// UE 5.6.1 SceneView.cpp:480-546, Common.ush:1378-1382. One reverse-Z
// unprojection for all pixel consumers. Finite far depth is valid zero.
vec3 drReceiver(uvec2 pixel,uvec2 size,float depth,float a,float b,vec2 scale,mat3 basis,vec2 jitterPixels) {
    precise float d=b/(depth+a);
    precise vec2 ndc;
    if (jitterPixels==vec2(0.0)) ndc=vec2(ivec2(2u*pixel+1u)-ivec2(size))/vec2(size);
    else ndc=(2.0*(vec2(pixel)+0.5-jitterPixels)-vec2(size))/vec2(size);
    precise vec3 point=basis*vec3(d*(ndc/scale),d);
    return point;
}
