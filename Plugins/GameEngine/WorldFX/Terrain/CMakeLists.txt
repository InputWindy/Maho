# `Terrain.dll` -- the INDEPENDENT GPU CDLOD terrain mechanism (M2-A):
#
#   1. **Deterministic fantasy height field + CPU CDLOD quadtree.** `GenerateFantasyHeightmap` builds a
#      multi-octave RIDGED multifractal mountain range, carves eroded river valleys, terraces the gentle
#      grass slopes and derives an eight-channel ecology splat map (grass / moss / rock / flowers / sand /
#      snow / dirt / gravel) from height + slope + curvature. `SelectCdlodNodes(CameraPos, Planes[6], ...)`
#      walks the quadtree from the root, AABB-culls against the six frustum planes and subdivides by the
#      level's split radius, emitting a flat array of 64-byte `FTerrainPatchInstance` records.
#   2. **Continuous vertex morphing.** The vertex stage snaps every vertex towards its PARENT lattice with
#      a per-vertex factor derived from the camera distance, and the per-level morph range is exactly the
#      level's split radius -- so a patch reaches `t == 1` (parent lattice) at the same distance at which
#      its parent takes over. Shared edges carry identical world positions and both sides sample the SAME
#      height texel, so the LOD switch is crack-free by construction, not by a stitch pass.
#   3. **Eight-layer Height-Lerp + steep-slope triplanar.** `EffectiveWeight[i] = max(Splat[i] +
#      HeightBias[i] * HeightContrast[i] - (MaxWeight - BlendDepth), 0)`, then normalised: a grass seam
#      shows rock and a sand edge meets stone sharply instead of dissolving into semi-transparent mud.
#      Above `1 - N.y > SlopeThreshold` the detail is blended from three `pow(abs(N), 4)` projections.
#      The CPU reference (`EvaluateTerrainSurfaceCpu`) and the GPU shader are the same expression tree.
#   4. **Native RVT bake provider.** `GetRvtBakeProvider()` implements
#      `IVirtualTextureBakeProvider::OnBakeVirtualPage` and bakes any `(PageX, PageY, MipLevel)` with a
#      compute dispatch into the pool's `136 x 136` physical tile -- 4 px protective border included, and
#      replicated by clamping the local coordinate so the seam is filter-clean.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS Terrain.dll`):
#   INTERFACE_DEPS  Math                  (`Public/Terrain/ITerrain.h` names `FVec2` / `FVec3` / `FMat4`)
#                   RHI.Interfaces        (`FRHITextureHandle` / `IRHICommandList` in the GPU half:
#                                          header-only, so `RHI.dll` is reached at RUN time, never at link)
#                   VirtualTexture.Interfaces (`IVirtualTextureBakeProvider` -- the WHOLE coupling between
#                                          this plugin and virtual texturing: one pure interface header)
#   PRIVATE_DEPS    Render.Interfaces     (`IRenderService` as the GLSL -> SPIR-V bridge, in Private only)
#                   Log.Interfaces        (the log macros resolve through the service registry)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# Independence red line: this target names NO `Water` / `Foliage` / `Atmosphere` / `PostProcess` /
# `NanoMesh` / `GPUDriven` / `Projects/*` symbol and includes no such header. A consumer links only the
# header-only `Terrain.Interfaces` target and resolves `GetTerrain()` at run time, so the whole mechanism
# disappears from the process when this DLL is not installed -- and with no `VirtualTexture.dll` the
# terrain still renders through its own direct-draw path (`VirtualTexture` is an OPTIONAL accelerator).
#
# `Math` / `RHI` / `Render` / `VirtualTexture` are all configured BEFORE `Plugins/GameEngine/`, so naming
# their header-only `.Interfaces` targets here is a forward reference the configure order already
# satisfies.
maho_add_plugin(
	NAME Terrain
	TYPE Runtime
	HEADERS
		Public/Terrain/ITerrain.h
		Private/TerrainCdlod.h
		Private/TerrainShaders.h
	SOURCES
		Private/TerrainModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
		VirtualTexture.Interfaces
	PRIVATE_DEPS
		Render.Interfaces
		Log.Interfaces
)
