# The GAME-ENGINE CONTENT plugins: procedural content generation, in the order a consumer needs them.
#
# This directory is the new home of the engine-side content mechanisms (no app assumption, no project
# header, no render type) that used to be copied into every project. The first family is `PCG`:
#   `PCGGeom`  procedural hard-surface geometry, vertex weathering, batching, bone rigs and 2-bone IK.
#
# Every plugin here depends ONLY on the header-only `*.Interfaces` targets of `Plugins/` (never on a
# plugin `.lib`), so it installs in a CLI / server / headless process exactly like it does in the game.
add_subdirectory(PCG)