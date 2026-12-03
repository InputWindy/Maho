# The project side of Maho -- `Projects/DefaultGame`.
#
# Everything concrete and game/editor-specific lives below this directory, physically separated from
# the engine mechanisms:
#   StandardAssets   every standard asset type + its byte formats (stb_image / OBJ)     [DLL]
#   Components       the standard ECS components (header-only)                          [INTERFACE]
#   SceneMirror      the Game -> Render snapshot bridge                                  [DLL]
#   RenderKit        the standard vertex factory, built-in meshes, GPU mirrors, 3-RT kit  [DLL]
#   MeshFeature      the 3D draw feature                                                 [DLL]
#   UIFeature        the sole ImGui translation boundary                                 [DLL]
#   Editor/          the editor framework + panels + the DCC importer                    [Editor only]
#
# `Plugins/` (the engine side) never includes anything from here; the samples are the only place the
# two layers meet, and they do it through `GetService<T>()` at runtime (zero plugin `.lib` imports).
add_subdirectory(Plugins)