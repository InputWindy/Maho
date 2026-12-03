# 《几猫》3A gameplay plugin (`JimaoWorld.dll` + header-only `JimaoWorld.Interfaces`).
#
# This is the ONLY thing in the process that knows what a "berth 04", a "PAC-9", a "Hound", a "relay"
# or a "JIMAO 3A" title screen is. Everything it draws is built at run time out of the engine's own
# procedural mechanisms (`PCGGeom` meshes, `PCGMaterial` PBR presets, `PCGTex2D` ground / stencil maps,
# `PCGAudio` synthesis, `Physics` colliders) and submitted as a pure-value `FJimaoFrameScene` to
# `JimaoRender.dll`.
#
# Zero cross-plugin `.lib`:
#   INTERFACE_DEPS  Math / Platform.Interfaces                  (named by the PUBLIC header: FVec3 +
#                                                                FInputFrame in the Tick signature)
#   PRIVATE_DEPS    JimaoRender.Interfaces PCGGeom.Interfaces PCGMaterial.Interfaces
#                   PCGTex2D.Interfaces PCGAudio.Interfaces Physics.Interfaces Script.Interfaces
#                   Paths.Interfaces Log.Interfaces             (all header-only)
#   => `dumpbin /DEPENDENTS JimaoWorld.dll` == MahoCore.dll + CRT + KERNEL32.dll
#
# Zero `Projects/DefaultGame/` dependency: the plugin resolves every service anonymously through
# `Maho::GetService<T>()`, and it owns its own level, weapon and enemy content.
maho_add_plugin(
	NAME JimaoWorld
	TYPE Runtime
	HEADERS
		Public/JimaoWorld/IJimaoWorld.h
		Private/JimaoWorldInternal.h
	SOURCES
		Private/JimaoWorldModule.cpp
		Private/JimaoHarbourBuilder.cpp
		Private/JimaoWeaponBuilder.cpp
		Private/JimaoEnemyAI.cpp
		Private/JimaoMissionHud.cpp
	INTERFACE_DEPS
		Math
		Platform.Interfaces
	PRIVATE_DEPS
		JimaoRender.Interfaces
		Render.Interfaces
		PCGGeom.Interfaces
		PCGMaterial.Interfaces
		PCGTex2D.Interfaces
		PCGAudio.Interfaces
		Physics.Interfaces
		Script.Interfaces
		Paths.Interfaces
		Log.Interfaces
)