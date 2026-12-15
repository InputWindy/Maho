# Whitelisted pure-mechanism engine plugins (ME-01 Clean Rebuild)

# 1. Foundation (Platform & Base + Data & Assets)
add_subdirectory(Foundation/Common)
add_subdirectory(Foundation/Platform)
add_subdirectory(Foundation/Math)
add_subdirectory(Foundation/Asset)
add_subdirectory(Foundation/StandardAssets)

# 2. World bottom (pure containers & spatial partitioning)
add_subdirectory(World/WorldPartition)
add_subdirectory(World/ECS)
add_subdirectory(Physics/Physics.Interfaces)
add_subdirectory(Physics/PhysicsPhysX)

# 3. Rendering mechanisms (zero runtime shader compiler)
add_subdirectory(Rendering/RHI)
add_subdirectory(Rendering/ShaderProgram)
add_subdirectory(Rendering/Render)
add_subdirectory(Rendering/Material)

# 4. WorldFX (physical atmosphere & HDR post-processing)
add_subdirectory(WorldFX/Atmosphere)
add_subdirectory(WorldFX/PostProcess)

# 5. World top + Rendering top
add_subdirectory(World/Components)
add_subdirectory(World/GameWorld)
add_subdirectory(World/SceneMirror)
add_subdirectory(Rendering/RenderKit)
add_subdirectory(Rendering/SceneRenderer)

# 6. Scripting (optional runtime layer — pure presentation omits all three DLLs)
add_subdirectory(Scripting/Script)
add_subdirectory(Scripting/LuaScript)
add_subdirectory(Scripting/ScriptBindings)
