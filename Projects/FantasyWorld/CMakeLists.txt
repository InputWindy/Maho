# The project side of 《FantasyWorld》 (`Projects/FantasyWorld`) — the THIRD independent game project.
#
# It is configured AFTER `Projects/DefaultGame` and `Projects/JimaoGame` and shares NOTHING with either:
# no header, no target, no `.lib`. Every engine capability is reached through the header-only
# `*.Interfaces` targets and anonymous `Maho::GetService<T>()` lookups, so
# `dumpbin /DEPENDENTS FantasyScene.dll` is `MahoCore.dll + CRT + KERNEL32.dll` and
# `dumpbin /DEPENDENTS FantasyWorld.exe` is `MahoRuntime.dll + MahoCore.dll + CRT + KERNEL32.dll`.
#
#   Plugins/  FantasyScene.dll  (the 100 %-PCG world recipe, the bake pipeline and the full render graph)
#   App/      FantasyWorld.exe  (the thin host: window, input, camera, time presets, PPM capture)
add_subdirectory(Plugins)
add_subdirectory(App)
