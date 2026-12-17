#version 450
// UE 5.6 VirtualTextureCommon.ush:107-152,259-286,781-871.
// One-mip atlas. Resolve every virtual tap independently, including
// both trilinear levels, at the actual dimensions of the hit mip.
layout(set=0,binding=4) uniform sampler2D vtPool;

struct VtLevel {
    uint requested;
    uint page;
    uint mip;
    uint slot;
    uvec2 generation;
    uvec2 location;
    uvec4 taps;
    vec4 rgba;
};

struct VtSample {
    vec4 rgba;
    float lod;
    uint count;
    uint levels;
    VtLevel fine;
    VtLevel coarse;
};

void vtTouch(uint r,uint p,bool requested) {
    uint c=vtTable[10]+vtIndex(r,p)*3u;
    if (atomicOr(vtFeedback[c],1u)==0u) {
        uint i=atomicAdd(vtFeedback[0],1u);
        if (i>=vtTable[1]) { vtFault(7u); return; }
        uint q=vtTable[11]+i*2u;
        vtFeedback[q]=r;
        vtFeedback[q+1u]=p;
    }
    if (atomicAdd(vtFeedback[c+(requested?1u:2u)],1u)==~0u) vtFault(8u);
}

// Subtract full periods before adding the footprint offset. This also
// preserves fractional offsets of a large wrapped UV and avoids overflow.
float vtFold(float u,float offset,uint mode) {
    if (mode==2u) return clamp(u+offset,0.0,1.0);
    float period=mode==1u?1.0:2.0;
    float sum=(u-trunc(u/period)*period)+(offset-trunc(offset/period)*period);
    // Tiny negative repeat coordinates can round to 1 after folding.
    // Keep the last tile in that case. The integer index is bounded below.
    if (mode==1u) return sum-floor(sum);
    float a=mod(abs(sum),period);
    return a<=1.0?a:period-a;
}

int vtEdge(int x,int n,uint mode) {
    // For folded coordinates the two exterior taps can only be -1 and n.
    if (x<0) return mode==1u?n-1:0;
    if (x>=n) return mode==1u?0:n-1;
    return x;
}

vec4 vtLinear(vec4 t,bool srgb) {
    if (srgb) t.rgb=mix(pow((t.rgb+0.055)/1.055,vec3(2.4)),t.rgb/12.92,
        lessThanEqual(t.rgb,vec3(0.04045)));
    return t;
}

// A read-only consumer uses the same lookup and filtering but owns its
// own failure channel. Neither touches nor errors enter the feedback ring.
bool vtSampleFault(bool feedback,uint code) {
    if (feedback) vtFault(code);
    return false;
}

bool vtFilter(uint r,uint layer,vec2 uv,uint mip,bool feedback,out VtLevel l) {
    uint b=vtResource(r);
    uint side=vtTable[b+6u],border=vtTable[b+7u];
    bool srgb=vtTable[vtTable[b+2u]+layer]==1u;
    for (uint j=mip;j<vtTable[b+5u];++j) {
        uint m=vtTable[b+3u]+j*4u;
        uvec2 extent=vtPair(m);
        vec2 center=uv*vec2(extent);
        uvec2 tile=side==0u?uvec2(0u):min(uvec2(center),extent-1u)/side;
        uint p=vtTable[vtTable[m+3u]+tile.y*vtTable[m+2u]+tile.x]+layer+1u;
        if (p==0u || p>vtTable[b+11u]) return vtSampleFault(feedback,9u);
        if (j==mip) {
            l.requested=p;
            if (feedback) vtTouch(r,p,true);
        }
        uint e=vtEntry(vtIndex(r,p));
        if (vtTable[e]==0u) continue;
        l.page=p;
        l.mip=j;
        l.slot=vtTable[e]-1u;
        l.generation=vtPair(e+1u);
        if (!vtOwned(r,p,l.slot,l.generation)) return vtSampleFault(feedback,10u);
        if (feedback) vtTouch(r,p,false);

        uvec2 origin=uvec2(l.slot%vtTable[7],l.slot/vtTable[7])*vtPair(5u);
        vec2 local=center-vec2(tile*side)-0.5;
        ivec2 left=ivec2(floor(local));
        vec2 weight=fract(local);
        vec4 colors[4];
        for (uint k=0u;k<4u;++k) {
            ivec2 pos=left+ivec2(k&1u,k>>1u);
            if (side==0u) {
                pos=ivec2(vtEdge(pos.x,int(extent.x),vtTable[b+8u]),
                          vtEdge(pos.y,int(extent.y),vtTable[b+9u]));
            } else {
                pos+=ivec2(border);
                if (any(greaterThanEqual(uvec2(pos),uvec2(side+2u*border))))
                    return vtSampleFault(feedback,11u);
            }
            uvec2 loc=origin+uvec2(pos);
            if (k==0u) l.location=loc;
            vec4 t=texelFetch(vtPool,ivec2(loc),0);
            l.taps[k]=packUnorm4x8(t);
            colors[k]=vtLinear(t,srgb);
        }
        l.rgba=mix(mix(colors[0],colors[1],weight.x),
                   mix(colors[2],colors[3],weight.x),weight.y);
        return true;
    }
    return vtSampleFault(feedback,12u);
}

// UE SceneData.ush:832-845, PackUnpack.ush:263-276. IEEE 754 binary32
// subnormals have no hidden bit. Work on bits before any FP operation:
// the arithmetic unit may flush subnormals and the reciprocal of FLT_MAX.
vec4 vtScale(uvec4 bits,out int exponent) {
    uvec4 fields=bits>>23u;
    uvec4 fraction=bits&0x007fffffu;
    uvec4 significand=fraction|(min(fields,uvec4(1u))<<23u);
    ivec4 e=ivec4(max(fields,uvec4(1u)))-127;
    exponent=max(max(e.x,e.y),max(e.z,e.w));
    ivec4 powers=max(ivec4(0),127+e-exponent);
    return (vec4(significand)/8388608.0)*uintBitsToFloat(uvec4(powers)<<23u);
}

// VirtualTextureCommon.ush:132-152. Round both squared terms before
// adding them, so fragment and compute agree on the mip fraction.
float vtLength(vec2 gradient,vec2 extent) {
    precise float u=gradient.x*extent.x;
    precise float v=gradient.y*extent.y;
    precise float uu=u*u;
    precise float vv=v*v;
    precise float squared=uu+vv;
    precise float result=sqrt(squared);
    return result;
}

// The scaled footprint is normal. Keep its integer exponent exact for
// power-of-two LOD transitions, including a negative local exponent.
float vtLogLength(float v,int exponent) {
    uint bits=floatBitsToUint(v);
    int local=int(bits>>23u)-127;
    float mantissa=uintBitsToFloat((bits&0x007fffffu)|0x3f800000u);
    precise float fraction=log2(mantissa);
    precise float level=float(exponent+local)+fraction;
    return level;
}

// With explicit LOD dx and dy are unused. Gradient inputs must describe
// continuous, unwrapped UVs. Always consume the boolean before reading o.
bool vtSample(uint r,uvec2 generation,uvec2 snapshot,uint layer,vec2 uv,
              bool gradients,vec2 dx,vec2 dy,float lodOrBias,uint maxAniso,bool feedback,out VtSample o) {
    if (r>=vtTable[0] || vtPair(8u)!=snapshot || vtPair(vtResource(r))!=generation ||
        layer>=vtTable[vtResource(r)+4u] || maxAniso<1u || maxAniso>16u ||
        any(isnan(uv)) || any(isinf(uv)) || isnan(lodOrBias) || isinf(lodOrBias) ||
        any(isnan(vec4(dx,dy))) || any(isinf(vec4(dx,dy)))) return vtSampleFault(feedback,13u);
    uint b=vtResource(r);
    precise float level=lodOrBias;
    vec2 axis=vec2(0.0);
    float span=0.0;
    o.count=1u;
    if (gradients) {
        vec2 extent=vec2(vtPair(vtTable[b+3u]));
        uvec4 bits=floatBitsToUint(vec4(dx,dy))&0x7fffffffu;
        if (bits==uvec4(0u)) level=0.0;
        else {
            int exponent;
            vec4 v=vtScale(bits,exponent);
            float x=vtLength(v.xy,extent);
            float y=vtLength(v.zw,extent);
            axis=x>=y?dx:dy;
            float major=max(x,y),minor=min(x,y);
            float limit=float(maxAniso);
            // Equivalent to H-min(H-L,log2(limit)). Avoid exp2(log2(...))
            // at integer tap boundaries. A zero minor axis uses the limit.
            precise float limited=major/limit;
            precise float mip=vtLogLength(max(minor,limited),exponent);
            level=mip+lodOrBias;
            span=1.0-max(minor/major,1.0/limit);
            o.count=minor==0.0?maxAniso:uint(ceil(min(major/minor,limit)));
        }
    }
    o.lod=clamp(level,0.0,float(vtTable[b+5u]-1u));
    o.levels=fract(o.lod)>0.0?2u:1u;
    o.rgba=vec4(0.0);
    for (uint i=0u;i<o.count;++i) {
        // Each tap already filters one minor-axis width. Space the centers
        // over the remaining footprint. At integral ratios these are the
        // usual midpoints, and near isotropy the centers converge smoothly.
        float t=o.count>1u ? float(i)/float(o.count-1u)-0.5 : 0.0;
        vec2 offset=axis*(t*span);
        vec2 folded=vec2(vtFold(uv.x,offset.x,vtTable[b+8u]),vtFold(uv.y,offset.y,vtTable[b+9u]));
        VtLevel fine,coarse;
        if (!vtFilter(r,layer,folded,uint(o.lod),feedback,fine)) return false;
        vec4 c=fine.rgba;
        if (i==0u) o.fine=fine;
        if (o.levels==2u) {
            if (!vtFilter(r,layer,folded,uint(o.lod)+1u,feedback,coarse)) return false;
            c=mix(c,coarse.rgba,fract(o.lod));
            if (i==0u) o.coarse=coarse;
        }
        o.rgba+=c;
    }
    o.rgba/=float(o.count);
    return true;
}

bool vtSample(uint r,uvec2 generation,uvec2 snapshot,uint layer,vec2 uv,
              bool gradients,vec2 dx,vec2 dy,float lodOrBias,uint maxAniso,out VtSample o) {
    return vtSample(r,generation,snapshot,layer,uv,gradients,dx,dy,lodOrBias,maxAniso,true,o);
}
