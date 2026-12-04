# `Foliage.dll` -- the INDEPENDENT GPU grass-sea mechanism (M2-C):
#
#   1. **GPU compute generation, zero CPU blade storage.** `Foliage.Generate` lays multi-layer density
#      grids around the camera, jitters every cell with a deterministic float-only hash, samples the
#      caller's `R32_SFloat` height map (steep slope => no grass), samples the caller's density / ecology
#      mask, sphere-tests the six frustum planes, applies a distance fade-out and `atomicAdd`s the
#      survivors into a 32 B `FFoliageBladeGpu` compact list while bumping the indirect command's
#      `instanceCount`. The whole sea is then ONE `DrawIndexedIndirect`.
#      Mobile (Vulkan 1.1) has no indirect path at all -- `IRHICommandList::DrawIndexedIndirect` is a
#      documented no-op stub there -- so the plugin switches to a CPU-side DETERMINISTIC placement pass
#      over the same layer plan (same hash, same filters), uploads the identical 32 B records through the
#      mapped ring and issues ONE `DrawIndexed`. The grass is genuinely rasterized on BOTH tiers; only
#      the generator differs.
#
#   2. **Multi-frequency rolling wind + a 128x128 `R16G16_SFloat` interaction field.**
#      The wind is a travelling gust wave plus a flutter octave plus a lateral sway, and the vertex stage
#      applies it as `bend * (h * h)` so a blade root is pinned to the ground to the last bit while the
#      tip arcs. `Foliage.Interaction` decays the previous field by `exp(-dt * RecoverySpeed)`, adds up to
#      32 `FFoliageInteractor` radial pushes, clamps the magnitude, re-projects the field when the camera
#      moves a whole texel (so it "scrolls with the world" instead of crawling) and resets the indirect
#      arguments -- the frame's first dispatch, so the reset can never race the atomic append.
#
#   3. **Ground-colour seam + back-lit translucency.** The vertex stage samples an OPTIONAL external
#      ground-colour texture (`<0.4>`, typically a terrain colour map or the RVT physical atlas) and
#      blends the blade root into it, so grass never reads as a sticker standing on the soil; the pixel
#      stage adds `pow(max(dot(-ViewDir, SunDir), 0), 4)` translucency, so a low sun behind the meadow
#      makes it glow.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS Foliage.dll`):
#   INTERFACE_DEPS  Math            (`Public/Foliage/IFoliage.h` names `FVec2` / `FVec3` / `FMat4`)
#                   RHI.Interfaces  (`FRHITextureHandle` / `IRHICommandList`: header-only, so `RHI.dll` is
#                                    reached at RUN time through `Maho::GetRHI()`, never at link time)
#   PRIVATE_DEPS    Render.Interfaces (`IRenderService` as the GLSL -> SPIR-V bridge, in Private only)
#                   Log.Interfaces    (the log macros resolve through the service registry)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# Independence red line: this target names NO `Terrain` / `Water` / `Atmosphere` / `PostProcess` /
# `NanoMesh` / `GPUDriven` / `VirtualTexture` / `VoxelSDF` / `SurfaceCache` / `Projects/*` symbol and
# includes no such header. EVERY external texture it consumes -- the height map, the density / ecology
# mask and the optional ground colour -- arrives as a plain `FRHITextureHandle` in `FFoliageDrawDesc`.
# A consumer links only the header-only `Foliage.Interfaces` target and resolves `GetFoliage()` at run
# time, so the whole mechanism disappears from the process when this DLL is not installed.
#
# `Math` / `RHI` / `Render` are configured BEFORE `Plugins/GameEngine/`, so naming their header-only
# `.Interfaces` targets here is a forward reference the configure order already satisfies.
maho_add_plugin(
	NAME Foliage
	TYPE Runtime
	HEADERS
		Public/Foliage/IFoliage.h
		Private/FoliageMath.h
		Private/FoliageShaders.h
	SOURCES
		Private/FoliageModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
	PRIVATE_DEPS
		Render.Interfaces
		Log.Interfaces
)
