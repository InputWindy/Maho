# The project side of 《几猫》 (`Projects/JimaoGame`) — a completely independent game project.
#
# It is configured AFTER `Projects/DefaultGame` and shares NOTHING with it: no header, no target, no
# `.lib`. `JimaoRender.dll` reaches the engine through the header-only `*.Interfaces` targets
# (`Render` / `RHI` / `Math` / `PCGGeom` / `PCGMaterial` / `PCGTex2D`), exactly like a third-party
# project plugin would, so `dumpbin /DEPENDENTS JimaoRender.dll` is
# `MahoCore.dll + CRT + KERNEL32.dll` and nothing else. `JimaoWorld.dll` follows the same rule with the
# PCG / Physics / Platform / Script interfaces, and `Jimao3A.exe` links only `MahoRuntime` + headers.
#
#   Plugins/  JimaoRender.dll (the 《几猫》 render pipeline)
#             JimaoWorld.dll  (the harbour level + PAC-9 + Hound/Gull AI + mission + HUD)
#   App/      Jimao3A.exe     (the PC shipping executable)
#   Tests/    the standalone verification executables (`JimaoRenderTest.exe`)
add_subdirectory(Plugins)
add_subdirectory(App)
add_subdirectory(Tests)