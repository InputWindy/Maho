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
