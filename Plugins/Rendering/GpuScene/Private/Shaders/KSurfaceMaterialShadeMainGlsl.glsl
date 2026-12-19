#version 450
// Material.Shade / Material.ShadeTextures: each covered pixel becomes the
// compact PBR surface documented in GpuScene/ISurfaceMaterial.h. Only the
// material evaluation lives here; direct and indirect lighting consume the
// packed record later. The texture loop mirrors KSurfaceShadeMainGlsl.glsl
// (UE VirtualTextureCommon.ush:520-558,781-815) so residency feedback is
// reported exactly once per view.
const uint KMAT_VERSION = 1u;
const uint KMAT_HEADER = 32u;
const uint KMAT_TEMP_VECTORS = 5u;
const uint KMAT_GBUFFER_VECTORS = 2u;
const uint KMAT_COVERED = 1u;
const uint KMAT_FRONT = 2u;
const uint KMAT_TWO_SIDED = 4u;
const uint KMAT_HAS_NORMAL = 8u;
const uint KMAT_HAS_ORM = 16u;
const uint KMAT_HAS_EMISSIVE = 32u;
const uint KMAT_HAS_COAT = 64u;
const uint KMAT_UNLIT = 128u;
// FPbrShadingDesc::EnergyConservation travels in the push block's reserved
// word and becomes a material flag bit so the BxDF consumers read the exact
// per-view switch without a second SSBO or any change to LightWork.
const uint KMAT_ENERGY_CONSERVATION = 256u;
const uint KMAT_SM_FOLIAGE = 2u;
const uint KMAT_SM_UNLIT = 5u;

shared uint matCounts[32];
shared uint matPublished;

bool matPublication()
{
    const uint pixels = drWidth() * drHeight();
    return drSource[0] == DR_VERSION && drSource[1] == vfWork.View &&
        drSource[2] == drWidth() && drSource[3] == drHeight() && drSource[13] == 0u &&
        uvec2(drSource[4], drSource[5]) == vfDisplay() &&
        uvec2(drSource[6], drSource[7]) == vfInstallation() &&
        uvec2(drSource[8], drSource[9]) == vfMapping() &&
        gsTable[0] == GS_VERSION &&
        pixels <= uint(mTemp.length()) / KMAT_TEMP_VECTORS &&
        pixels <= uint(mGBuffer.length()) / KMAT_GBUFFER_VECTORS &&
        drAfterTables(pixels, vfWork.Capacity) <= uint(drSource.length());
}

void main()
{
    const uint lane = gl_LocalInvocationID.x;
    if (lane < 32u) matCounts[lane] = 0u;
    if (lane == 0u) matPublished = matPublication() ? 1u : 0u;
    barrier();

    const uint index = srLinearInvocation();
    const uint pixels = drWidth() * drHeight();
    if (matPublished == 0u)
    {
        if (index == 0u) atomicCompSwap(mReport[10], 0u, 1u);
    }
    else
    {
        if (index == 0u)
        {
            mReport[0] = KMAT_VERSION;
            mReport[1] = vfWork.View;
            mReport[2] = drWidth();
            mReport[3] = drHeight();
            mReport[4] = drSource[4];
            mReport[5] = drSource[5];
            mReport[6] = drSource[6];
            mReport[7] = drSource[7];
            mReport[8] = drSource[8];
            mReport[9] = drSource[9];
        }
        if (index < pixels)
        {
            const uint base = index * KMAT_TEMP_VECTORS;
            const uvec4 rec0 = mTemp[base + 0u];
            const uvec4 rec1 = mTemp[base + 1u];
            const uint outBase = index * KMAT_GBUFFER_VECTORS;
            uvec4 data0 = uvec4(0u);
            uvec4 data1 = uvec4(0u);

            if (rec1.w != 0u)
            {
                // Material.Resolve publishes an exact fault code in the status word.
                atomicCompSwap(mReport[10], 0u, rec1.w);
            }
            else if ((rec0.z & KMAT_COVERED) != 0u)
            {
                const uvec4 rec2 = mTemp[base + 2u];
                const uvec4 rec3 = mTemp[base + 3u];
                const uvec4 rec4 = mTemp[base + 4u];

                const uint materialIndex = rec0.x;
                const uint materialAddress = rec0.y;
                const uint flags = rec0.z;
                const uint roleMask = rec0.w;
                const GsRaster raster = gsRaster(GsSection(materialIndex, 0u, materialAddress));
                const GsMaterialPbr mat = gsMaterialPbr(materialIndex);

                vec3 N = uintBitsToFloat(rec1.xyz);
                if (any(isnan(N)) || any(isinf(N)) || dot(N, N) == 0.0) N = vec3(0.0, 0.0, 1.0);
                N = normalize(N);
                const vec4 tangent = uintBitsToFloat(rec2);
                const vec2 uv = uintBitsToFloat(rec3.xy);
                const vec2 uvDx = uintBitsToFloat(rec3.zw);
                const vec2 uvDy = uintBitsToFloat(rec4.xy);

                vec3 baseColor = clamp(raster.baseColor.rgb, 0.0, 1.0);
                float materialAO = 1.0;
                float roughness = clamp(mat.roughness, 0.001, 1.0);
                float metallic = clamp(mat.metallic, 0.0, 1.0);
                float specular = clamp(mat.specular, 0.0, 1.0);
                const float emissiveIntensity = max(mat.emissiveIntensity, 0.0);
                const float maxEmissive = max(vfWork.MaxEmissiveValue, 0.0);
                const float normalStrength = max(vfWork.NormalMapStrength, 0.0);
                vec3 emissiveSample = vec3(0.0);
                bool emissiveSampled = false;
                vec2 normalSample = vec2(0.0);
                bool normalSampled = false;
                bool ormSampled = false;
                uint error = 0u;
                uint textureSamples = 0u;
                uint textureRequests = 0u;
                uint textureMisses = 0u;

#ifdef VF_WITH_TEXTURES
                if ((flags & 16u) != 0u)
                {
                    uint mask = roleMask;
                    // UE/ProjectImporter pack ORM as R=AO, G=Roughness, B=Metallic.
                    // Independent channels are only consumed when no ORM role is bound.
                    const bool hasOrmRole = (roleMask & 4u) != 0u;
                    if (hasOrmRole) mask &= ~(16u | 32u | 64u);
                    while (mask != 0u && error == 0u)
                    {
                        const uint role = uint(findLSB(mask));
                        mask &= mask - 1u;
                        const uint r = materialAddress + 20u + role * 4u;
                        const uint textureResource = gsTable[r];
                        if (textureResource == ~0u) continue;
                        VtSample tex;
                        if (!vtSample(textureResource, uvec2(gsTable[r + 2u], gsTable[r + 3u]), vfMapping(),
                                      gsTable[r + 1u], uv, true, uvDx, uvDy, 0.0, 1u, tex))
                        {
                            error = 19u;
                            break;
                        }
                        atomicAdd(matCounts[24u + role], 1u);
                        textureSamples += 1u;
                        textureRequests += tex.levels;
                        if (tex.fine.requested != tex.fine.page) textureMisses += 1u;
                        if (tex.levels == 2u && tex.coarse.requested != tex.coarse.page) textureMisses += 1u;

                        if (role == 0u)
                        {
                            baseColor = clamp(baseColor * tex.rgba.rgb, 0.0, 1.0);
                        }
                        else if (role == 1u)
                        {
                            normalSample = tex.rgba.xy;
                            normalSampled = true;
                        }
                        else if (role == 2u)
                        {
                            materialAO = clamp(tex.rgba.r, 0.0, 1.0);
                            roughness = clamp(tex.rgba.g, 0.001, 1.0);
                            metallic = clamp(tex.rgba.b, 0.0, 1.0);
                            ormSampled = true;
                        }
                        else if (role == 3u)
                        {
                            emissiveSample = tex.rgba.rgb;
                            emissiveSampled = true;
                        }
                        else if (role == 4u)
                        {
                            roughness = clamp(tex.rgba.r, 0.001, 1.0);
                        }
                        else if (role == 5u)
                        {
                            metallic = clamp(tex.rgba.r, 0.0, 1.0);
                        }
                        else if (role == 6u)
                        {
                            materialAO = clamp(tex.rgba.r, 0.0, 1.0);
                        }
                    }
                }
                else if ((roleMask & 1u) != 0u && (flags & 4u) != 0u)
                {
                    error = 19u;
                }
#else
                // A view built without the texture consumer must reject a
                // material that declares texture roles, exactly as the legacy
                // Surface.Shade path does. A material with no texture roles and
                // valid UVs must still publish its compact GBuffer.
                if (roleMask != 0u) error = 19u;
#endif

                if (error != 0u)
                {
                    atomicCompSwap(mReport[10], 0u, error);
                }
                else
                {
                    bool normalMapped = false;
                    if (normalSampled)
                    {
                        // UE UnpackNormalMap + TransformTangentNormalToWorld. The stored
                        // tangent frame is intentionally not orthogonalized before the
                        // transform (MaterialTemplate.ush:4287-4289,4708-4717).
                        const vec3 tangentNormal = matUnpackNormalMap(normalSample, normalStrength);
                        if ((flags & 64u) != 0u)
                        {
                            const vec3 T = tangent.xyz;
                            const vec3 B = cross(N, T) * tangent.w;
                            const vec3 worldNormal = T * tangentNormal.x + B * tangentNormal.y + N * tangentNormal.z;
                            if (!any(isnan(worldNormal)) && !any(isinf(worldNormal)) && dot(worldNormal, worldNormal) > 0.0)
                            {
                                N = normalize(worldNormal);
                                normalMapped = true;
                            }
                        }
                    }
                    // Two-sided back-face flip, applied with and without a normal map.
                    if ((flags & KMAT_FRONT) == 0u) N = -N;

                    const bool foliage = mat.shadingModelType == KMAT_SM_FOLIAGE;
                    const bool unlit = mat.shadingModelType == KMAT_SM_UNLIT;
                    const bool clearCoatActive = (mat.clearCoat > 0.0) && !foliage && !unlit;

                    vec3 emissive;
                    if (emissiveSampled)
                    {
                        // ProjectImporterTypes.h:362-366: an emissive map with a
                        // zero scalar factor still emits its texture * intensity.
                        if (mat.emissive == vec3(0.0)) emissive = emissiveSample * emissiveIntensity;
                        else emissive = mat.emissive * emissiveSample * emissiveIntensity;
                    }
                    else
                    {
                        emissive = mat.emissive * emissiveIntensity;
                    }
                    emissive = min(pbrSanitizeColor(emissive), vec3(maxEmissive));
                    baseColor = pbrSanitizeColor(baseColor);
                    materialAO = clamp(materialAO, 0.0, 1.0);
                    roughness = clamp(roughness, 0.001, 1.0);
                    metallic = clamp(metallic, 0.0, 1.0);
                    specular = clamp(specular, 0.0, 1.0);

                    float custom0 = 0.0;
                    float custom1 = 0.0;
                    float custom2 = 0.0;
                    float custom3 = 0.0;
                    if (foliage)
                    {
                        custom0 = clamp(mat.subsurfaceOpacity, 0.0, 1.0);
                        custom1 = mat.subsurfaceColor.r;
                        custom2 = mat.subsurfaceColor.g;
                        custom3 = mat.subsurfaceColor.b;
                    }
                    else if (clearCoatActive)
                    {
                        custom0 = clamp(mat.clearCoat, 0.0, 1.0);
                        custom1 = clamp(mat.clearCoatRoughness, 0.0, 1.0);
                    }

                    uint materialFlags = KMAT_COVERED;
                    if ((flags & KMAT_FRONT) != 0u) materialFlags |= KMAT_FRONT;
                    if (raster.twoSided) materialFlags |= KMAT_TWO_SIDED;
                    if (normalMapped) materialFlags |= KMAT_HAS_NORMAL;
                    if (ormSampled) materialFlags |= KMAT_HAS_ORM;
                    if (any(greaterThan(emissive, vec3(0.0)))) materialFlags |= KMAT_HAS_EMISSIVE;
                    if (clearCoatActive) materialFlags |= KMAT_HAS_COAT;
                    if (unlit) materialFlags |= KMAT_UNLIT;
                    if (vfWork.Reserved != 0u) materialFlags |= KMAT_ENERGY_CONSERVATION;

                    MatGBufferData D;
                    D.BaseColor = baseColor;
                    D.MaterialAO = materialAO;
                    D.Metallic = metallic;
                    D.Specular = specular;
                    D.Roughness = roughness;
                    D.ShadingModelType = mat.shadingModelType;
                    D.ShadingWorldNormal = N;
                    D.Emissive = emissive;
                    D.Custom0 = custom0;
                    D.Custom1 = custom1;
                    D.Custom2 = custom2;
                    D.Custom3 = custom3;
                    D.MaterialFlags = materialFlags;
                    const MatGBuffer G = matPackGBuffer(D);
                    data0 = G.Data0;
                    data1 = G.Data1;

                    atomicAdd(matCounts[12], 1u);
                    if (normalMapped) atomicAdd(matCounts[14], 1u);
                    if (ormSampled) atomicAdd(matCounts[15], 1u);
                    if (any(greaterThan(emissive, vec3(0.0)))) atomicAdd(matCounts[16], 1u);
                    if (foliage) atomicAdd(matCounts[17], 1u);
                    if (clearCoatActive) atomicAdd(matCounts[18], 1u);
                    atomicAdd(matCounts[19], textureSamples);
                    atomicAdd(matCounts[20], textureRequests);
                    atomicAdd(matCounts[21], textureMisses);
                }
            }
            else
            {
                atomicAdd(matCounts[13], 1u);
            }

            mGBuffer[outBase] = data0;
            mGBuffer[outBase + 1u] = data1;
        }
    }

    barrier();
    if (lane >= 12u && lane < KMAT_HEADER && matCounts[lane] != 0u)
        atomicAdd(mReport[lane], matCounts[lane]);
}
