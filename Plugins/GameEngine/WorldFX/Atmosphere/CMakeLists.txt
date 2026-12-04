# `Atmosphere.dll` -- the INDEPENDENT physical-atmosphere / height-fog / froxel-volume-fog / CSM
# mechanism (M1-A):
#
#   1. **Bruneton / Hillaire multiple-scattering sky.** Three GPU `R16G16B16A16_SFloat` LUTs --
#      `TransmittanceLUT` (256x64), `MultiScatteringLUT` (32x32, 64-direction Fibonacci sphere) and
#      `SkyViewLUT` (192x108, non-linear horizon-dense mapping) -- integrated from Rayleigh + Mie +
#      OZONE absorption. No gradient approximation anywhere: the sky is a real radiative-transfer
#      precompute.
#   2. **Analytic exponential height fog** (exact ray integral with the `|k*dy| < 1e-4` Taylor branch
#      that keeps a horizontal ray from becoming 0/0) and a native `Texture3D` **80x45x64 Froxel**
#      volume fog (`FroxelScatterExtinction` + `FroxelIntegrated`, exponential depth slices,
#      Henyey-Greenstein phase, CSM-shadowed god rays, Beer-Lambert forward integration).
#   3. **4-cascade PSSM sun CSM** with log-linear splits, light-space TEXEL SNAPPING and the
#      `WorldTexelSize` a normal-offset bias needs -- plus the standard GLSL snippet `KAtmosphereGlsl`
#      (cascade select + transition blend + 9-tap Poisson PCF + height fog + froxel sampling).
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS Atmosphere.dll`):
#   INTERFACE_DEPS  Math            (`Public/Atmosphere/IAtmosphere.h` names `FVec3` / `FMat4`)
#                   RHI.Interfaces  (`FRHITextureHandle` / `IRHICommandList` in the GPU half:
#                                    header-only, so `RHI.dll` is reached at RUN time through
#                                    `Maho::GetRHI()`, never at link time)
#   PRIVATE_DEPS    Render.Interfaces (`IRenderFeature` / `IRDGBuilder` / the GLSL -> SPIR-V bridge in
#                                      the Private sources only)
#                   Log.Interfaces    (the log macros resolve through the service registry)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# Independence red line: this target names NO `PostProcess` / `NanoMesh` / `GPUDriven` / `VirtualTexture`
# / `SpatialAccel` / `VoxelSDF` / `SurfaceCache` interface and its sources include no such header. A
# consumer links only the header-only `Atmosphere.Interfaces` target and resolves `GetAtmosphere()` at
# run time, so the whole mechanism disappears from the process (and every consumer falls back to its own
# sky / fog path) when this DLL is not installed.
#
# `Math` / `RHI` / `Render` are all configured BEFORE this directory (`Plugins/CMakeLists.txt` ->
# `add_subdirectory(GameEngine)` is the LAST entry), so naming their header-only `.Interfaces` targets
# here is a forward reference the configure order already satisfies.
maho_add_plugin(
	NAME Atmosphere
	TYPE Runtime
	HEADERS
		Public/Atmosphere/IAtmosphere.h
		Private/AtmosphereMath.h
		Private/AtmosphereShaders.h
	SOURCES
		Private/AtmosphereModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
	PRIVATE_DEPS
		Render.Interfaces
		Log.Interfaces
)
