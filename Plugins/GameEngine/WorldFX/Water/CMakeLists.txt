# `Water.dll` -- the INDEPENDENT water-optics mechanism (M2-B):
#
#   1. **Multiple Gerstner waves (4..8 directional trains).** `FGerstnerWave` carries direction / steepness
#      / wavelength / speed; `WaterClampWaves` scales the whole stack so that `sum(Steepness) <= 0.95`,
#      which is the exact condition under which the Gerstner horizontal Jacobian can never reach zero --
#      i.e. the surface can never fold through itself and the crests can never knot. The CPU reference
#      (`EvaluateGerstnerCpu`) returns the displaced position plus the tangent / bitangent / normal, and
#      the GLSL in `KWaterGlsl` is the same expression tree, so a buoyancy probe, a wading character and
#      the pixel stage all agree.
#   2. **Vlachos dual-phase flowmap.** `Phase0 = fract(t * FlowSpeed)`, `Phase1 = fract(... + 0.5)`,
#      `Blend = |2 * Phase0 - 1|`, and the two flow-offset detail layers are cross-faded by
#      `w0 = 1 - Blend` / `w1 = Blend`: the layer that is about to wrap is exactly the one whose weight
#      has reached zero, so the streaming pattern never pops back.
#   3. **Physical optics.** Beer-Lambert absorption `T = exp(-AbsorptionRGB * WaterDepth)` (shallow cyan ->
#      deep gem blue with the plan's `{0.42, 0.14, 0.06}`), a screen-space refraction whose offset is
#      DEPTH-GATED against the scene depth (an offset that lands on geometry above the surface falls back
#      to the un-offset uv, which is what removes the ghost), two-source shoreline foam (water depth plus
#      an OPTIONAL external distance field), Schlick Fresnel with the physical `F0 = 0.02` into an optional
#      `samplerCube` sky, a GGX sun glitter lobe and a double-layer counter-flowing Voronoi seabed caustic.
#   4. **Reverse-Z throughout.** Reconstruction of the seabed world position goes through the INVERSE of
#      the Reverse-Z `ViewProj` (near == 1.0, far == 0.0), and the water pass depth-tests with `Greater`
#      against a clear of `0.0`.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS Water.dll`):
#   INTERFACE_DEPS  Math            (`Public/Water/IWater.h` names `FVec2` / `FVec3` / `FMat4`)
#                   RHI.Interfaces  (`FRHITextureHandle` / `IRHICommandList`: header-only, so `RHI.dll` is
#                                    reached at RUN time through `Maho::GetRHI()`, never at link time)
#   PRIVATE_DEPS    Render.Interfaces (`IRenderService` as the GLSL -> SPIR-V bridge, in Private only)
#                   Log.Interfaces    (the log macros resolve through the service registry)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# Independence red line: this target names NO `Terrain` / `Foliage` / `Atmosphere` / `PostProcess` /
# `NanoMesh` / `GPUDriven` / `VirtualTexture` / `VoxelSDF` / `SurfaceCache` / `Projects/*` symbol and
# includes no such header. EVERY external texture it consumes -- the opaque colour snapshot, the Reverse-Z
# scene depth, the optional shoreline distance field and the optional sky `TextureCube` -- arrives as a
# plain `FRHITextureHandle` in `FWaterDrawDesc`. A consumer links only the header-only `Water.Interfaces`
# target and resolves `GetWater()` at run time, so the whole mechanism disappears from the process when
# this DLL is not installed.
#
# `Math` / `RHI` / `Render` are all configured BEFORE `Plugins/GameEngine/`, so naming their header-only
# `.Interfaces` targets here is a forward reference the configure order already satisfies.
maho_add_plugin(
	NAME Water
	TYPE Runtime
	HEADERS
		Public/Water/IWater.h
		Private/WaterMath.h
		Private/WaterShaders.h
	SOURCES
		Private/WaterModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
	PRIVATE_DEPS
		Render.Interfaces
		Log.Interfaces
)
