# The WorldFX family: the ENGINE-SIDE world-effect mechanisms that every project composes and no
# project owns. They sit next to `GameEngine/PCG/` on purpose -- a procedural mesh bakery and a physical
# sky are the same kind of thing: reusable capability, zero business concept.
#
#   `Atmosphere`  physical (Bruneton / Hillaire) multiple-scattering sky LUTs -- Rayleigh + Mie + OZONE
#                 absorption, an analytic exponential height fog, a native `Texture3D` 80x45x64 Froxel
#                 volume fog, and a 4-cascade texel-snapped PSSM sun CSM, plus the standard GLSL snippet
#                 `KAtmosphereGlsl` a consumer pass includes.
#
#   `PostProcess` 5-level Jimenez 13-tap/9-tap Karis Bloom, a GPU 64-bin log-luminance histogram with
#                 percentile outlier rejection and log-space eye adaptation (a fully GPU-closed loop), the
#                 AgX / ACES-fitted / extended-Reinhard tone mappers, a fantasy Lift/Gamma/Gain grade with
#                 white balance and a vignette, IGN dithering and FXAA 3.11 Quality, plus the standard
#                 GLSL snippet `KPostProcessGlsl` a consumer pass includes.
#
# Every plugin here follows the SAME independence contract as `Plugins/SurfaceCache`:
#   - INTERFACE_DEPS   Math + RHI.Interfaces   (header-only: include paths, never a `.lib`)
#   - PRIVATE_DEPS     Render.Interfaces + Log.Interfaces
#   - `dumpbin /DEPENDENTS` therefore shows `MahoCore.dll + CRT + KERNEL32.dll` and NOTHING else, so the
#     whole mechanism disappears from the process when the DLL is not installed and every consumer falls
#     back to its own path.
#   - It names NO `PostProcess` / `NanoMesh` / `GPUDriven` / `VirtualTexture` / `SpatialAccel` /
#     `VoxelSDF` / `SurfaceCache` / `Projects/*` symbol, and the two WorldFX siblings never reference
#     each other.
add_subdirectory(Atmosphere)
add_subdirectory(PostProcess)
# `Terrain` is the third sibling (M2-A): a GPU CDLOD quadtree with continuous vertex morphing, an
# eight-layer Height-Lerp + steep-slope triplanar surface and a native `IVirtualTextureBakeProvider`.
# Its ONLY cross-plugin interface dependency is the header-only `VirtualTexture.Interfaces` -- the RVT is
# an optional accelerator, and with no `VirtualTexture.dll` installed the terrain renders through its own
# direct-draw path. `Water` / `Foliage` (M2-B / M2-C) are separate siblings that never name it.
add_subdirectory(Terrain)

# `Water` is the fourth sibling (M2-B): multiple Gerstner trains with an automatic `sum(Steepness) <= 0.95`
# anti-knot clamp, the Vlachos dual-phase flowmap, Reverse-Z Beer-Lambert depth absorption, depth-gated
# screen refraction, two-source shoreline foam, Schlick Fresnel + `TextureCube` reflection, a GGX sun lobe
# and double-layer counter-flowing Voronoi seabed caustics.
# Its dependency set is Math + RHI.Interfaces / Render.Interfaces / Log.Interfaces and NOTHING else: the
# scene colour, the Reverse-Z depth, the optional shoreline distance field and the optional sky cube all
# arrive as bare `FRHITextureHandle`s, so this DLL never names `Terrain`, `Foliage`, `Atmosphere`,
# `PostProcess`, `VoxelSDF` or `Projects/*`.
add_subdirectory(Water)

# `Foliage` is the fifth sibling (M2-C): a GPU compute grass-sea generator (multi-layer density grids +
# deterministic hash jitter + height-map slope / lake-bed / density / six-plane frustum filters + an atomic
# compact append), ONE `DrawIndexedIndirect` per layer on the Vulkan 1.3 Core desktop baseline (GPU Compute +
# `DrawIndexedIndirect` is the ONLY real generation/rendering path -- there is no CPU fallback), a
# multi-frequency rolling wind applied as `bend * h*h`, a 128x128 `R16G16_SFloat` interaction bend field that
# recovers elastically by `exp(-dt * RecoverySpeed)` and re-projects by whole texels, a ground-colour seam and
# a back-lit subsurface term.
# Its dependency set is Math + RHI.Interfaces / Render.Interfaces / Log.Interfaces and NOTHING else: the
# height map, the density mask and the optional ground colour all arrive as bare `FRHITextureHandle`s, so
# this DLL never names `Terrain`, `Water`, `Atmosphere`, `PostProcess`, `VirtualTexture`, `NanoMesh`,
# `GPUDriven` or `Projects/*`.
add_subdirectory(Foliage)

# `VolumetricCloud` is the sixth sibling (M3-A): a native `Texture3D` Perlin-Worley / Worley-FBM noise bake
# (64^3 base shape + 32^3 detail erosion + a 256^2 weather map, every lattice coordinate hashed after
# `mod(cell, period)` so the assets tile with zero seam), the Schneider Beer-Powder curve, the Wrenninge
# three-octave multiple-scattering sum with its dual-lobe Henyey-Greenstein silver lining, a `CloudType`
# driven height envelope, a 4x4 Bayer amortized raymarch with a `PrevViewProj` reprojection clamped to the
# history's own 3x3 neighbourhood, and a `256^2` `R8_UNorm` ground cloud-shadow map.
# Its dependency set is Math + RHI.Interfaces / Render.Interfaces / Log.Interfaces and NOTHING else: the
# opaque scene's Reverse-Z depth arrives as a bare `FRHITextureHandle`, so this DLL never names
# `Atmosphere`, `PostProcess`, `Terrain`, `Water`, `Foliage`, `VoxelSDF` or `Projects/*`.
add_subdirectory(VolumetricCloud)
