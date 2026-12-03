# Anonymous mesh-rendering feature plugin (`MeshFeature.dll`), a pure implementation plugin:
#   - no `Public/` directory at all: nothing includes this plugin, it only registers itself into
#     `IRenderService` through the frozen `Render.Interfaces` header;
#   - PRIVATE links only interface targets (`Render.Interfaces` / `SceneMirror.Interfaces` /
#     `RHI.Interfaces` / `Log.Interfaces` / `Math`), so its PE import table can never contain
#     `Render.dll`, `SceneMirror.dll`, `RHI.dll` or `vulkan-1.dll`;
#   - zero third-party headers: the shaders are GLSL strings compiled by `IRenderService`.
maho_add_plugin(
	NAME MeshFeature
	TYPE Runtime
	SOURCES
		Private/MeshFeatureModule.cpp
	PRIVATE_DEPS
		Config.Interfaces
		GPUDriven.Interfaces
		# The pure-CPU Cluster-LOD container (`FNanoMeshAsset`) this feature registers with the plugin.
		# Header-only: an include path and NO import, so `NanoMesh.dll` stays out of the PE import table.
		NanoMesh.Interfaces
		Render.Interfaces
		RenderKit.Interfaces
		SceneMirror.Interfaces
		RHI.Interfaces
		Log.Interfaces
		Math
)