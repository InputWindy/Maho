# The root configures the engine plugins first so project plugins can consume their interface targets.
add_subdirectory(Plugins)

# All three Runtime configurations build the same player.
add_subdirectory(App/MahoGamePlayer)
