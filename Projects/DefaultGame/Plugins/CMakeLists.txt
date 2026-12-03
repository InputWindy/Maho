# Project-side plugins of `DefaultGame`.
#
# Order matters only for `target_link_libraries` forward references: a plugin that names another
# plugin's header-only `*.Interfaces` target must be configured AFTER that target exists. Nothing here
# changes the runtime install order -- that is `StartupModules` + each module's own `Dependencies`.
#
#   StandardAssets -> Asset + Math        (concrete types + stb/OBJ codecs)
#   Components     -> Math + RHI values   (header-only)
#   GameWorld      -> ECS + Asset + StandardAssets (+ optional RenderKit at RUNTIME)
#   SceneMirror    -> GameWorld + Components + Math + RHI values
#   RenderKit      -> Render + Asset + StandardAssets + RHI + Math
#   MeshFeature    -> Render + RenderKit + SceneMirror + RHI
#   UIFeature      -> UI + Render + RenderKit + RHI + Platform
#   ScriptBindings -> Script + Platform (interfaces) + GameWorld/ECS/UI/Physics/Log (implementation)
add_subdirectory(StandardAssets)
add_subdirectory(Components)
add_subdirectory(GameWorld)
add_subdirectory(SceneMirror)
add_subdirectory(RenderKit)
add_subdirectory(MeshFeature)
add_subdirectory(UIFeature)
# The game-side script control surface. It names the engine plugins' header-only `.Interfaces` targets
# only, so it imports no plugin `.lib` -- and it is configured after `GameWorld`, whose header it uses.
add_subdirectory(ScriptBindings)

# The editor suite. Every target inside is `TYPE Editor`, so a `MAHO_TARGET_TYPE=Runtime` configure
# creates none of them and prints one `[Maho] Skipping Editor-only plugin` status line per plugin.
add_subdirectory(Editor)