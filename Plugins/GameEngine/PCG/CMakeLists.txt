# The PCG (procedural content generation) plugin family. Each entry below is a zero-app-assumption
# mechanism that a project composes; nothing here knows what a "level", a "weapon" or a "creature" is.
#
#   `PCGGeom`      hard-surface primitives + bevel + lathe + polygon-with-hole extrusion + Catmull-Rom
#                  tube + strut + vertex-colour weathering + mesh batching + bone rig + analytic 2-bone IK.
#   `PCGMaterial`  GPU compute procedural PBR material bakery: 29 kernels -> Albedo + ORM + Normal with a
#                  full mip chain, the periodic Sobel normal derivation, and 48 named PBR presets.
#   `PCGScatter`   CPU ecology scatter (Bridson blue noise + cross-layer suppression + road/river splines)
#                  and the offline `PCGGeom -> NanoMesh Cluster-LOD DAG + MeshSDF -> .masset` bakery.
#   `PCGTex2D`     CPU procedural 2D textures: ground mask, seamless detail/normal, road markings, smoke
#                  flipbook, additive FX atlas, bullet-decal atlas, weathered stencil signs, white noise.
#   `PCGAudio`     CPU procedural audio: 41 synthesized sounds + a software mixer with 3D pan, interior
#                  reverb and an optional Win32 `waveOut` output that degrades to silence on no device.
add_subdirectory(PCGGeom)
add_subdirectory(PCGMaterial)
add_subdirectory(PCGScatter)
add_subdirectory(PCGTex2D)
add_subdirectory(PCGAudio)