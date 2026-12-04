# Project-side plugins of 《FantasyWorld》.
#
#   FantasyScene -> Render + RHI + Math + the nine WorldFX / PCG / GPUDriven / SurfaceCache /
#                   VirtualTexture / VoxelSDF / SpatialAccel header-only `.Interfaces` targets.
#
# Nothing here may name a `DefaultGame` or `JimaoGame` target: `FantasyScene` owns its own fantasy recipe,
# its own PCG bake list, its own camera rig and its own render graph, which is what keeps the three
# projects truly decoupled.
add_subdirectory(FantasyScene)
