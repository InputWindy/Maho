# The project side of Maho -- `Projects/DefaultGame`.
#
# After the 8-domain reorganisation this tree is deliberately thin. The engine mechanisms (including the
# eleven plugins that had become fully engine-generic: `StandardAssets`, `Components`, `GameWorld`,
# `SceneMirror`, `RenderKit`, `SceneRenderer`, `UIFeature`, `ScriptBindings` and `Editor/*`) live under
# `Plugins/<Domain>/` -- see `docs/MAHO_PLUGINS_REORG_PLAN.md`. What remains here is genuinely
# project-specific:
#   Plugins/ProjectImporter   what a converted UE project directory means (`world_scene_manifest.json`)
#   App/MahoGamePlayer        the pure-Runtime shipping game host (`MahoGamePlayer.exe`)
#
# `Plugins/` (the engine side) never includes anything from here; the samples are the only place the two
# layers meet, and they do it through `GetService<T>()` at runtime (zero plugin `.lib` imports).
#
# `Plugins/` below is the PROJECT plugin directory (`Projects/DefaultGame/Plugins`). It is added AFTER the
# engine tree, which the root `CMakeLists.txt` has already configured, so every header-only
# `*.Interfaces` target `ProjectImporter` names (`GameWorld` / `ECS` / `SceneMirror` / `RenderKit` /
# `StandardAssets` ...) already exists. `ProjectImporter` is reached through this one
# `add_subdirectory(Plugins)` call and is added NOWHERE else -- adding the same source directory twice
# would stop the configure.
add_subdirectory(Plugins)

# M-F4-A: the PURE Runtime shipping game host (`MahoGamePlayer.exe`).
#
# It is added unconditionally -- unlike `Samples/AgentHost`, which is gated on the Editor target type --
# because a shipped game and the editor that authors it are built from ONE tree: `runtime-shipping`,
# `runtime-release` AND `editor-release` all produce the executable, so the shipping host can never
# drift away from the content format the editor writes. The target links nothing but `MahoRuntime`
# (plus header-only `*.Interfaces` include paths), so it stays a zero-editor-dependency host even in
# the Editor configure where every `TYPE Editor` plugin exists.
add_subdirectory(App/MahoGamePlayer)