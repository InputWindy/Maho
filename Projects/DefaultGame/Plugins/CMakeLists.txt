# Project-side plugins of `DefaultGame`.
#
# After the 8-domain reorganisation this directory holds exactly ONE plugin: `ProjectImporter`, the world
# importer. Everything that had become fully engine-generic (`StandardAssets`, `Components`, `GameWorld`,
# `SceneMirror`, `RenderKit`, `SceneRenderer`, `UIFeature`, `ScriptBindings` and the whole `Editor/` suite)
# now lives under `Plugins/` in its functional domain -- see `docs/MAHO_PLUGINS_REORG_PLAN.md`.
#
# `ProjectImporter` stays project-side on purpose: "what a converted UE project directory means" is a
# project decision, and `Plugins/` knows nothing about a `world_scene_manifest.json`.
#
# Build order: `Projects/DefaultGame/CMakeLists.txt` calls `add_subdirectory(Plugins)` AFTER
# `add_subdirectory(Plugins)` (the engine tree), so every header-only `*.Interfaces` target this plugin
# names (`GameWorld` / `ECS` / `SceneMirror` / `RenderKit` / `StandardAssets` ...) already exists.
add_subdirectory(ProjectImporter)