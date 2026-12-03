# 《几猫》3A render-pipeline plugin (`JimaoRender.dll` + header-only `JimaoRender.Interfaces`).
#
# This is the ONLY thing that knows what a "rainy night harbour", a "PAC-9 rifle", a "holosight" or a
# "HUD" is. `Render.dll` / `RHI.dll` stay pure mechanism: this plugin contributes a `Setup`, a
# `Scene3D`, a `PostProcess` and a `UI` stage feature to the flat RDG and owns every render target,
# pipeline and shader it uses.
#
# Zero cross-plugin `.lib`:
#   INTERFACE_DEPS  Render / RHI / Math / PCGGeom / PCGMaterial / PCGTex2D  (all header-only)
#   PRIVATE_DEPS    Log.Interfaces                                          (header-only log macros)
#   => `dumpbin /DEPENDENTS JimaoRender.dll` == MahoCore.dll + CRT + KERNEL32.dll
#
# Zero `Projects/DefaultGame/` dependency: the plugin registers its OWN `IVertexFactory`
# (`FJimaoVertexFactory`, Private/JimaoVertexFactory.cpp), so it never needs `RenderKit.dll`.
maho_add_plugin(
	NAME JimaoRender
	TYPE Runtime
	HEADERS
		Public/JimaoRender/IJimaoRender.h
		Private/JimaoRenderInternal.h
		Private/JimaoRenderModule.h
		Private/JimaoRenderShaders.h
		Private/JimaoVertexFactory.h
	SOURCES
		Private/JimaoVertexFactory.cpp
		Private/JimaoRenderModule.cpp
		Private/JimaoRenderPasses3D.cpp
		Private/JimaoRenderPostPasses.cpp
	INTERFACE_DEPS
		Render.Interfaces
		RHI.Interfaces
		Math
		PCGGeom.Interfaces
		PCGMaterial.Interfaces
		PCGTex2D.Interfaces
	PRIVATE_DEPS
		Log.Interfaces
)