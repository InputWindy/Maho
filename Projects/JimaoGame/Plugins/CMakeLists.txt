# Project-side plugins of 《几猫》.
#
#   JimaoRender -> Render + RHI + Math + PCGGeom + PCGMaterial + PCGTex2D   (interface headers only)
#   JimaoWorld  -> JimaoRender + the PCG content factories + Physics + Platform + Script + Paths
#
# Nothing here may name a `DefaultGame` target: `JimaoRender` owns its own vertex factory, its own
# render targets and its own material table, and `JimaoWorld` owns the whole harbour / weapon / enemy /
# mission content, which is what keeps the two projects truly decoupled.
add_subdirectory(JimaoRender)
add_subdirectory(JimaoWorld)