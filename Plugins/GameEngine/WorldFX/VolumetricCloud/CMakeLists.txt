# `VolumetricCloud.dll` -- the INDEPENDENT volumetric-cloud mechanism (M3-A):
#
#   1. **Native `Texture3D` cloud noise, baked by three GPU compute dispatches.** `BaseShapeNoise3D`
#      (64^3 `R8G8B8A8_UNorm`: `R` = Perlin-Worley, `G/B/A` = the 4 / 8 / 16 Worley FBM octaves),
#      `DetailErosionNoise3D` (32^3, the 8 / 16 / 32 erosion octaves) and `WeatherMap2D`
#      (256^2: coverage / rain absorption / cloud type). Every lattice coordinate is hashed AFTER
#      `mod(cell, period)`, so each asset is a true 3D / 2D torus and a `repeat` sampler tiles it forever
#      with ZERO seam -- one 64^3 volume covers a 6 km sky. The CPU mirror of every bake kernel lives in
#      `Private/VolumetricCloudMath.h`, which is what lets the demo compare GPU texels against a host
#      reference instead of merely checking that the dispatch did not crash.
#
#   2. **Beer-Powder + Wrenninge multiple scattering + a dual-lobe HG silver lining.** The Schneider curve
#      `2 exp(-d) (1 - exp(-2 d))` is exactly 0 at d == 0 and peaks at d == ln(3)/2, so a cloud rim glows
#      while a thick core turns to "sugar powder"; the three-octave sum
#      `sum a^n exp(-d b^n) HG(cos, g0 c^n, g1 c^n)` is strictly greater than single scattering (its n = 0
#      term IS single scattering), which is what removes the dead-black cloud base. The `CloudType` channel
#      drives a per-shape height envelope: a flat base, a rounded top, a towering anvil.
#
#   3. **4x4 Bayer temporal reconstruction with a clamped reprojection.** 1/16 of the pixels march per frame
#      (`rank == frameIndex % 16`), the other 15/16 re-project `PrevViewProj` into the previous
#      `R16G16B16A16_SFloat` history and are clamped to its own 3x3 neighbourhood, and
#      `bFullResolutionThisFrame` forces the whole frame to march for captures and deterministic
#      regressions. The march itself skips empty space at 1.6x per step and snaps back to the fine step on
#      the first hit.
#
#   4. **A ground `CloudShadowMap` (`256^2` `R8_UNorm`).** An independent compute pass integrates the same
#      density function along the sun ray from each ground texel and stores the transmittance, ready for a
#      terrain / water / foliage shader to sample as a drifting cloud shadow.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS VolumetricCloud.dll`):
#   INTERFACE_DEPS  Math            (`Public/VolumetricCloud/IVolumetricCloud.h` names `FVec2`/`FVec3`/`FMat4`)
#                   RHI.Interfaces  (`FRHITextureHandle` / `IRHICommandList` in the GPU half: header-only,
#                                    so `RHI.dll` is reached at RUN time through `Maho::GetRHI()`, never at
#                                    link time)
#   PRIVATE_DEPS    Render.Interfaces (`IRenderService` as the GLSL -> SPIR-V bridge, in Private only)
#                   Log.Interfaces    (the log macros resolve through the service registry)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# Independence red line: this target names NO `Atmosphere` / `PostProcess` / `Terrain` / `Water` / `Foliage`
# / `GPUParticles` / `VoxelSDF` / `NanoMesh` / `GPUDriven` / `VirtualTexture` / `SurfaceCache` /
# `Projects/*` symbol and its sources include no such header. The ONLY external texture the mechanism
# consumes is the opaque scene's Reverse-Z depth, and it arrives as a bare `FRHITextureHandle` in
# `FCloudRenderDesc`. A consumer links only the header-only `VolumetricCloud.Interfaces` target and resolves
# `GetVolumetricCloud()` at run time, so the whole mechanism disappears from the process when this DLL is
# not installed.
#
# `Math` / `RHI` / `Render` are all configured BEFORE this directory (`Plugins/CMakeLists.txt` ->
# `add_subdirectory(GameEngine)` is the LAST entry), so naming their header-only `.Interfaces` targets here
# is a forward reference the configure order already satisfies.
maho_add_plugin(
	NAME VolumetricCloud
	TYPE Runtime
	HEADERS
		Public/VolumetricCloud/IVolumetricCloud.h
		Private/VolumetricCloudMath.h
		Private/VolumetricCloudShaders.h
	SOURCES
		Private/VolumetricCloudModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
	PRIVATE_DEPS
		Render.Interfaces
		Log.Interfaces
)
