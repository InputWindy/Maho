# Anonymous generic asset plugin (`Asset.dll`): `IAssetService` -- the asynchronous, PURE-CPU,
# FORMAT-FREE import / export / catalog mechanism over `TAssetCodec<T>`, plus the UE-style `.masset`
# content-root registry and the UE `IoStore`-style block-compressed `.mpack` container
# (`<Asset/AssetPackContainer.h>`, zero third-party compression: the `FastLz` LZ77 codec is in-tree).
#
# Purity (verified with `dumpbin /DEPENDENTS`, see docs/M4_HANDOFF.md):
#   - **No Math, no RHI, no Render, no Platform, no image / mesh format, no zlib / zstd / lz4 / oodle
#     -- build level AND run time.** Only the standalone BinaryData headers are public.
#     `PRIVATE_DEPS` is the five header-only `.Interfaces` targets `Paths` / `Name` / `Log` / `VFS` /
#     `Config`. R0 / A5 of `docs/MAHO_ENGINEERING_RED_LINES.md`: the decode worker count used to be read
#     from the `MAHO_ASSET_DECODE_WORKERS` environment variable (an invisible per-shell switch) and is
#     now a configuration value, which is why this plugin declares the `Config` interfaces target.
#     `Asset.vcxproj`'s `AdditionalIncludeDirectories` therefore contains no `Math` / `RHI` /
#     `Render` / `ThirdParty/*` / `Projects` path, and no `.lib` of another plugin is linked: this DLL
#     can be installed in a window-less, Vulkan-less CLI process and exercised in full.
#   - `Paths` / `Name` / `Log` / `VFS` / `Config` are OPTIONAL at run time: they are resolved through
#     `GetService<T>()`, so an Asset-only host works with a plain relative / absolute path, and a
#     `'/'`-rooted path is read through the virtual file system only when `VFS.dll` is installed.
#   - The concrete asset types (`FTexture2DAsset`, `FStaticMeshAsset`, `FMaterialAsset`,
#     `FPrefabAsset`) and every byte format (`stb_image`, OBJ) live in the project-side
#     `Projects/DefaultGame/Plugins/StandardAssets` plugin. The four files below are the whole build.
maho_add_plugin(
	NAME Asset
	TYPE Runtime
	HEADERS
		Public/Asset/IAsset.h
		Public/Asset/AssetContainer.h
		Public/Asset/AssetPackContainer.h
	SOURCES
		Private/AssetModule.cpp
	INTERFACE_DEPS
		BinaryData
	PRIVATE_DEPS
		Paths.Interfaces
		Name.Interfaces
		Log.Interfaces
		VFS.Interfaces
		Config.Interfaces
)
