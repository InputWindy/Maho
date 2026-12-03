# Anonymous generic asset plugin (`Asset.dll`): `IAssetService` -- the asynchronous, PURE-CPU,
# FORMAT-FREE import / export / catalog mechanism over `TAssetCodec<T>`, plus the UE-style `.masset`
# content-root registry.
#
# Purity (verified with `dumpbin /DEPENDENTS`, see docs/M4_HANDOFF.md):
#   - **No Math, no RHI, no Render, no Platform, no image / mesh format -- build level AND run time.**
#     There is NO `INTERFACE_DEPS` at all (not even `Math`), and `PRIVATE_DEPS` is the three
#     header-only `.Interfaces` targets `Paths` / `Name` / `Log`. `Asset.vcxproj`'s
#     `AdditionalIncludeDirectories` therefore contains no `Math` / `RHI` / `Render` / `ThirdParty/stb`
#     / `Projects` path, and no `.lib` of another plugin is linked: this DLL can be installed in a
#     window-less, Vulkan-less CLI process and exercised in full.
#   - `Paths` / `Name` / `Log` / `VFS` are OPTIONAL at run time: they are resolved through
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
	SOURCES
		Private/AssetModule.cpp
	PRIVATE_DEPS
		Paths.Interfaces
		Name.Interfaces
		Log.Interfaces
		VFS.Interfaces
)