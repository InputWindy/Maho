# The GAME-ENGINE CONTENT plugins: procedural content generation, in the order a consumer needs them.
#
# This directory is the new home of the engine-side content mechanisms (no app assumption, no project
# header, no render type) that used to be copied into every project. The first family is `PCG`:
#   `PCGGeom`  procedural hard-surface geometry, vertex weathering, batching, bone rigs and 2-bone IK.
#
# Every plugin here depends ONLY on the header-only `*.Interfaces` targets of `Plugins/` (never on a
# plugin `.lib`), so it installs in a CLI / server / headless process exactly like it does in the game.
add_subdirectory(PCG)
# `WorldFX/` is the sibling family of ENGINE-SIDE WORLD EFFECTS (physical sky, volumetric fog, cascaded
# shadows): pure mechanism, zero business concept, and -- exactly like `PCG/` -- zero cross-plugin
# `.lib`. `Atmosphere` is the first entry; it is configured after `PCG/` because both families only
# need the `Math` / `RHI.Interfaces` / `Render.Interfaces` header-only targets, which `Plugins/` has
# already created by the time this directory is added.
add_subdirectory(WorldFX)