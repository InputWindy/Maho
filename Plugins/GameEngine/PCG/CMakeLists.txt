# The PCG (procedural content generation) plugin family. Each entry below is a zero-app-assumption
# mechanism that a project composes; nothing here knows what a "level", a "weapon" or a "creature" is.
#
#   `PCGScatter`   CPU ecology scatter (Bridson blue noise + cross-layer suppression + road/river splines)
#                  and the offline `FScatterSourceMesh -> NanoMesh Cluster-LOD DAG + MeshSDF -> .masset`
#                  bakery. It owns its own lightweight source-mesh value type and has zero dependency on
#                  any geometry plugin.
add_subdirectory(PCGScatter)
