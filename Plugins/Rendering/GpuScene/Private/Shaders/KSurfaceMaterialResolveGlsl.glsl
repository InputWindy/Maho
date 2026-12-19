#version 450
// Material.Resolve: rebuild the exact analytic tangent frame for the covered
// pixels published by Surface.Shade. This duplicates the surface geometry
// kernel's decode rules (NaniteVertexFactory.ush:607-699,834-863,915-960 and
// NaniteAttributeDecode.ush:787-815) instead of reading a derivative that does
// not exist in the compact surface record.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
const uint SM_TEMP_VECTORS = 5u;

struct SmVertex
{
    vec3 local;
    vec3 normal;
    vec4 tangent;
    vec2 rawUv;
    vec2 uv;
    uint valid;
};

// Same attribute availability rules as the production surface geometry kernel.
uint smVertex(VfCluster c, VfFace face, GsRaster raster, uint flags, uint tangentOffset,
              uvec3 sourceType, uint vertex, out SmVertex v)
{
    v.local = vec3(0.0);
    v.normal = vec3(0.0);
    v.tangent = vec4(0.0);
    v.rawUv = vec2(0.0);
    v.uv = vec2(0.0);
    v.valid = 0u;
    uvec3 bits;
    if (!geoPosition(c.mesh, vertex, bits)) return 18u;
    v.local = uintBitsToFloat(bits);
    if (sourceType.x != VF_MISSING)
    {
        uint x, y, z;
        if (!geoWord(c.mesh, 6u, vertex, x) || !geoWord(c.mesh, 7u, vertex, y) ||
            !geoWord(c.mesh, 8u, vertex, z)) return 18u;
        vec3 normal;
        if (vfDirection(c.scene, uintBitsToFloat(uvec3(x, y, z)), true, normal))
        {
            v.normal = normal;
            v.valid |= VF_NORMAL;
        }
    }
    if ((v.valid & VF_NORMAL) != 0u && sourceType.y != VF_MISSING && sourceType.y != VF_DERIVATIVES)
    {
        uint x, y, z, w;
        if (!geoWord(c.mesh, tangentOffset, vertex, x) ||
            !geoWord(c.mesh, tangentOffset + 1u, vertex, y) ||
            !geoWord(c.mesh, tangentOffset + 2u, vertex, z) ||
            !geoWord(c.mesh, tangentOffset + 3u, vertex, w)) return 18u;
        vec4 tangent;
        if (vfAxisTangent(c.scene, uintBitsToFloat(uvec4(x, y, z, w)), v.normal, tangent))
        {
            v.tangent = tangent;
            v.valid |= VF_TANGENT;
        }
    }
    if ((flags & 4u) != 0u)
    {
        uint x, y;
        if (!geoWord(c.mesh, 13u, vertex, x) || !geoWord(c.mesh, 14u, vertex, y)) return 18u;
        vec2 uv;
        if (vfUv(face, raster, uvec2(x, y), uv))
        {
            if (any(isnan(uv)) || any(isinf(uv))) return 18u;
            v.uv = uv;
            v.rawUv = uintBitsToFloat(uvec2(x, y));
            v.valid |= VF_UV;
        }
    }
    return 0u;
}

uint smGeometry(uint pixel, DrVisibility hit, VfCluster c, VfFace face, GsRaster raster,
                out vec3 outNormal, out vec4 outTangent, out vec2 outUv,
                out vec2 outUvDx, out vec2 outUvDy, out uint outFlags, out uint outRoleMask)
{
    outNormal = vec3(0.0);
    outTangent = vec4(0.0);
    outUv = vec2(0.0);
    outUvDx = vec2(0.0);
    outUvDy = vec2(0.0);
    outFlags = 0u;
    outRoleMask = 0u;

    const uint descriptor = face.descriptorIndex;
    const uint flags = gDirectory[descriptor + 3u];
    const uint streams = gDirectory[descriptor + 6u];
    uvec3 sourceType = uvec3(vfSource(flags, streams, VF_NORMAL),
        vfSource(flags, streams, VF_TANGENT), vfSource(flags, streams, VF_UV));
    uint tangentOffset = 9u;
    if (raster.tangentSlotAuthored)
    {
        if (raster.tangentSlot == 255u) sourceType.y = VF_DERIVATIVES;
        else
        {
            if (raster.tangentSlot >= 4u || gDirectory[descriptor + 7u + 3u * raster.tangentSlot] != 4u)
                return 18u;
            tangentOffset = 15u + 4u * raster.tangentSlot;
            sourceType.y = VF_AUXILIARY;
        }
    }

    SmVertex v0, v1, v2;
    uint error = smVertex(c, face, raster, flags, tangentOffset, sourceType, face.words[2u], v0);
    if (error != 0u) return error;
    error = smVertex(c, face, raster, flags, tangentOffset, sourceType, face.words[3u], v1);
    if (error != 0u) return error;
    error = smVertex(c, face, raster, flags, tangentOffset, sourceType, face.words[4u], v2);
    if (error != 0u) return error;

    vec3 local[3] = vec3[3](v0.local, v1.local, v2.local);
    vec2 raw[3] = vec2[3]((v0.valid & VF_UV) != 0u ? v0.rawUv : vec2(0.0),
        (v1.valid & VF_UV) != 0u ? v1.rawUv : vec2(0.0),
        (v2.valid & VF_UV) != 0u ? v2.rawUv : vec2(0.0));
    vec2 uv[3] = vec2[3](v0.uv, v1.uv, v2.uv);
    uint valid = (v0.valid & v1.valid & v2.valid) & (VF_NORMAL | VF_TANGENT | VF_UV);

    uvec2 p = uvec2(pixel % drWidth(), pixel / drWidth());
    SurfaceWeights w;
    if (!surfaceGradient(c.scene, local, vec2(p) + 0.5, w)) return 20u;
    uint dominant = w.b.y > w.b.x ? 1u : 0u;
    if (w.b.z > w.b[dominant]) dominant = 2u;

    vec3 normal = vec3(0.0);
    vec4 tangent = vec4(0.0);
    if ((valid & VF_NORMAL) == 0u ||
        !vfUnit(srInterpolate(v0.normal, v1.normal, v2.normal, w.b), normal))
    {
        valid &= ~(VF_NORMAL | VF_TANGENT);
    }
    else
    {
        if (sourceType.y == VF_DERIVATIVES)
        {
            if ((valid & VF_UV) != 0u && srDerivedTangent(c.scene, local, raw, normal, tangent))
                valid |= VF_TANGENT;
        }
        else if ((valid & VF_TANGENT) != 0u)
        {
            vec3 axis = srInterpolate(v0.tangent.xyz, v1.tangent.xyz, v2.tangent.xyz, w.b);
            vec3 projected;
            if (vfUnit(cross(cross(normal, axis), normal), projected))
            {
                const float Sign = dominant == 0u ? v0.tangent.w : (dominant == 1u ? v1.tangent.w : v2.tangent.w);
                tangent = vec4(projected, Sign);
            }
            else
            {
                valid &= ~VF_TANGENT;
            }
        }
    }

    vec2 uvValue = vec2(0.0);
    vec2 uvDx = vec2(0.0);
    vec2 uvDy = vec2(0.0);
    if ((valid & VF_UV) != 0u)
    {
        surfaceUv(w, uv, uvValue, uvDx, uvDy);
        if (!vfFinite(vec3(uvValue, uvDx.x)) || !vfFinite(vec3(uvDx.y, uvDy))) return 21u;
    }

    outNormal = normal;
    outTangent = tangent;
    outUv = uvValue;
    outUvDx = uvDx;
    outUvDy = uvDy;
    outFlags = srFlags(hit.front, c.scene, raster, valid);
    uint mask = 0u;
    for (uint role = 0u; role < GS_TEXTURE_ROLES; ++role)
        if (gsTable[face.binding.materialAddress + 20u + role * 4u] != ~0u) mask |= 1u << role;
    outRoleMask = mask;
    return 0u;
}

void main()
{
    const uint index = gl_GlobalInvocationID.x;
    const uint pixels = drWidth() * drHeight();
    if (index >= pixels) return;

    const uint base = index * SM_TEMP_VECTORS;
    for (uint k = 0u; k < SM_TEMP_VECTORS; ++k) mTemp[base + k] = uvec4(0u);

    if (!srPublication())
    {
        mTemp[base + 1u].w = 1u;
        return;
    }
    const uint pword = index * 8u;
    if (pword + 6u >= uint(mSurfacePixels.length()))
    {
        mTemp[base + 1u].w = 5u;
        return;
    }
    // Surface.Shade already resolved coverage, masking and texture validity.
    if ((mSurfacePixels[pword + 6u] & 1u) == 0u) return;

    const uvec2 words = srWinner(index);
    if (words == uvec2(0u))
    {
        mTemp[base + 1u].w = 5u;
        return;
    }
    const DrVisibility hit = drDecode(words);
    uvec2 triangle;
    if (words.y > floatBitsToUint(1.0) || !drResolve(hit, triangle))
    {
        mTemp[base + 1u].w = 2u;
        return;
    }
    VfCluster c;
    VfFace face;
    uint error = drOpen(triangle, c, face);
    if (error != 0u)
    {
        mTemp[base + 1u].w = error;
        return;
    }
    const GsRaster raster = gsRaster(face.binding);
    if (raster.blendModeType > VF_MASKED || (!hit.front && !raster.twoSided))
    {
        mTemp[base + 1u].w = 3u;
        return;
    }

    vec3 normal;
    vec4 tangent;
    vec2 uv, uvDx, uvDy;
    uint geomFlags, roleMask;
    error = smGeometry(index, hit, c, face, raster, normal, tangent, uv, uvDx, uvDy, geomFlags, roleMask);
    if (error != 0u)
    {
        mTemp[base + 1u].w = error;
        return;
    }
    if (!vfFinite(normal) || any(isnan(tangent)) || any(isinf(tangent)) ||
        any(isnan(uv)) || any(isinf(uv)) || any(isnan(uvDx)) || any(isinf(uvDx)) ||
        any(isnan(uvDy)) || any(isinf(uvDy)))
    {
        mTemp[base + 1u].w = 21u;
        return;
    }

    mTemp[base + 0u] = uvec4(face.binding.material, face.binding.materialAddress, geomFlags, roleMask);
    mTemp[base + 1u] = uvec4(floatBitsToUint(normal.x), floatBitsToUint(normal.y),
        floatBitsToUint(normal.z), 0u);
    mTemp[base + 2u] = floatBitsToUint(tangent);
    mTemp[base + 3u] = uvec4(floatBitsToUint(uv.x), floatBitsToUint(uv.y),
        floatBitsToUint(uvDx.x), floatBitsToUint(uvDx.y));
    mTemp[base + 4u] = uvec4(floatBitsToUint(uvDy.x), floatBitsToUint(uvDy.y), 0u, 0u);
}
