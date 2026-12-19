# `Terrain.dll` -- the INDEPENDENT terrain mechanism: the Nanite terrain tile builder, the
# co-sourced heightfield queries (visual + physics share ONE source of truth), the RVT splat export
# bridge and the seam verifier.
#
# Zero cross-plugin `.lib`: every dependency below is a header-only `*.Interfaces` target (or the
# header-only `Math` and `GeometryBuilder` targets). The private source resolves the log service at
# run time, so `dumpbin /DEPENDENTS Terrain.dll` shows only `MahoCore.dll + CRT + KERNEL32.dll`.
#
#   INTERFACE_DEPS  Math                    (`Public/Terrain/*.h` use `FVec3` / `FVec4` / `FVec2`)
#                   GeometryBuilder         (header-only interface target: GCLF / GHIE / GPAG)
#                   StandardAssets.Interfaces (`FStaticMeshAsset` / `FStaticMeshAuxSlot`)
#                   VirtualResource        (header-only MVRS planner / reader)
#                   VirtualTexture.Interfaces (`FRvtSplatInput` / `FRvtVolumeDesc` value contracts;
#                                            header-only, so no `VirtualTexture.dll` import edge)
#   PRIVATE_DEPS    Log.Interfaces        (the log macros resolve through the service registry)
#
# No custom `.glsl` / `.block` exists in this plugin, so `maho_embed_shaders` and
# `maho_generate_ubo_layout` are intentionally not called. The plugin is pure C++ data-plane code
# (like `GeometryBuilder`), which is why the builder entry points are inline in `Public/` headers and
# a consumer reaches them through `Terrain.Interfaces`, never through `Terrain.dll`.
#
# Configure order: `Plugins/CMakeLists.txt` adds `WorldFX/Terrain` after the `Rendering` group, so
# `GeometryBuilder`, `StandardAssets.Interfaces`, `VirtualResource` and `VirtualTexture.Interfaces`
# are already defined targets.
maho_add_plugin(
	NAME Terrain
	TYPE Runtime
	HEADERS
		Public/Terrain/ITerrain.h
		Public/Terrain/TerrainTypes.h
		Public/Terrain/TerrainSurface.h
		Public/Terrain/TerrainHeightfield.h
		Public/Terrain/TerrainTileBuilder.h
	SOURCES
		Private/TerrainModule.cpp
	INTERFACE_DEPS
		Math
		GeometryBuilder
		StandardAssets.Interfaces
		VirtualResource
		VirtualTexture.Interfaces
	PRIVATE_DEPS
		Log.Interfaces
)
