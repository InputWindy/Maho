# Project-side standard asset plugin (`StandardAssets.dll` + header-only `StandardAssets.Interfaces`).
#
# This is where every CONCRETE asset type and byte format lives. `Asset.dll` (an engine-mechanism
# plugin) knows only "bytes in, a caller-supplied codec, an owned payload out"; it has zero Math,
# zero stb and zero OBJ. The standard types travel here, so a project that wants different assets
# simply installs a different codec plugin instead of forking the engine.
#
# Scope: image + static-mesh authoring only.
#   - `TAssetCodec<FTexture2DAsset>` (PNG / JPG / TGA / BMP / GIF / PSD / HDR decode, PNG encode);
#   - `TAssetCodec<FStaticMeshAsset>` (Wavefront `.obj`, both directions);
#   - `TAssetCodec<FLegacyMaterialAsset>` / `TAssetCodec<FPrefabAsset>` (pure value payloads).
# There is deliberately NO character-pipeline half: that authoring pipeline is not part of this build
# and has no consumer, so its value types and builders are not part of this target. A project that
# needs them installs its own asset plugin.
#
# Layering:
#   - `INTERFACE_DEPS Asset.Interfaces Math`: `Public/StandardAssets/StandardAssets.h` names
#     `FAssetGuid` / `TAssetCodec` / `IAssetService` (Asset) and `FVec2` / `FVec3` / `FVec4` (Math).
#     The generated `StandardAssets.Interfaces` target therefore carries those include paths and NOTHING
#     from RHI / Render.
#   - `PRIVATE_DEPS Log.Interfaces`: a failed decode is logged through the shared log.
#   - `PRIVATE_DEPS Reflect.Interfaces`: the module publishes its reflected types at startup and
#     withdraws them at shutdown. It is a BUILD-time include path only -- `Reflect.dll` is NOT a
#     module dependency (the probe is `GetReflectRegistry() != nullptr`), so this plugin still installs
#     and runs in a process that has no reflection plugin at all (the pure-CLI asset tests do exactly
#     that).
#   - `stb_image.h` / `stb_image_write.h` are a PRIVATE include of this plugin's Private/ sources only,
#     and are compiled into exactly one translation unit (`Private/ImageDecoder.cpp`).
maho_add_plugin(
	NAME StandardAssets
	TYPE Runtime
	HEADERS
		Public/StandardAssets/StandardAssets.h
	SOURCES
		Private/ImageDecoder.cpp
		Private/ObjLoader.cpp
		Private/StandardAssetsModule.cpp
	INTERFACE_DEPS
		Asset.Interfaces
		Math
	PRIVATE_DEPS
		Log.Interfaces
		Reflect.Interfaces
)

target_include_directories(StandardAssets PRIVATE "${CMAKE_SOURCE_DIR}/ThirdParty/stb")
