# `PostProcess.dll` -- the INDEPENDENT HDR post-processing mechanism (M1-B):
#
#   1. **5-level Jimenez 2014 energy-conserving Bloom.** `Prefilter` (half resolution) applies the
#      soft-knee threshold AND the KARIS AVERAGE (a 4-tap `1/(1+luma)` weighted average, which is what
#      stops a sub-pixel specular from becoming a flickering firefly); `Downsample` runs the 13-tap
#      dual filter (COD:AW) from mip 0 to mip 4 (1/32); `Upsample` runs the 9-tap tent filter back up,
#      accumulating each level onto the coarser one. No cheap single gaussian anywhere.
#   2. **GPU 64-bin log-luminance histogram auto exposure.** A shared-memory histogram compute pass
#      (one atomic per tile) + a percentile pass that rejects the darkest `LowPercent` and the
#      brightest `HighPercent` of the PIXELS, an eye-adaptation smoothing in log space
#      (`AdaptSpeedUp` / `AdaptSpeedDown`) and a persistent `ExposureBuffer` the tone mapper reads.
#      The whole loop is GPU-closed: no frame ever reads the exposure back. `bAutoExposure = false`
#      locks a manual EV100 for exact colour-regression asserts.
#   3. **Three industrial tone mappers + a fantasy grade.** `AgX` (the real inset/outset matrices and
#      a monotone degree-6 contrast polynomial), `ACESFitted` (Hill RRT+ODT) and `ReinhardExtended`,
#      then white balance, Lift/Gamma/Gain, saturation / contrast, a vignette, sRGB encoding with IGN
#      dithering, and the luma packed into alpha for FXAA.
#   4. **FXAA 3.11 Quality**: edge gradient + tangent-direction endpoint search + sub-pixel blend.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS PostProcess.dll`):
#   INTERFACE_DEPS  Math            (`Public/PostProcess/IPostProcess.h` names `FVec3` / `FVec4`)
#                   RHI.Interfaces  (`FRHITextureHandle` / `IRHICommandList` in the GPU half:
#                                    header-only, so `RHI.dll` is reached at RUN time through
#                                    `Maho::GetRHI()`, never at link time)
#   PRIVATE_DEPS    Render.Interfaces (`IRenderFeature` / `IRDGBuilder` / the GLSL -> SPIR-V bridge in
#                                      the Private sources only)
#                   Log.Interfaces    (the log macros resolve through the service registry)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# Independence red line: this target names NO `Atmosphere` / `NanoMesh` / `GPUDriven` / `VirtualTexture`
# / `SpatialAccel` / `VoxelSDF` / `SurfaceCache` interface and its sources include no such header. A
# consumer links only the header-only `PostProcess.Interfaces` target and resolves `GetPostProcess()` at
# run time, so the whole mechanism disappears from the process (and every consumer falls back to its own
# path) when this DLL is not installed. The two WorldFX siblings never reference each other.
#
# `Math` / `RHI` / `Render` are all configured BEFORE this directory (`Plugins/CMakeLists.txt` ->
# `add_subdirectory(GameEngine)` is the LAST entry), so naming their header-only `.Interfaces` targets
# here is a forward reference the configure order already satisfies.
maho_add_plugin(
	NAME PostProcess
	TYPE Runtime
	HEADERS
		Public/PostProcess/IPostProcess.h
		Private/PostProcessMath.h
		Private/PostProcessShaders.h
	SOURCES
		Private/PostProcessModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
	PRIVATE_DEPS
		Render.Interfaces
		Log.Interfaces
)
