# `GPUParticles.dll` -- the INDEPENDENT GPU-particle mechanism (M3-B):
#
#   1. **A pure-GPU closed loop with ZERO readbacks.** `GPUParticles.Emit` spawns this frame's particles into
#      the slots an atomic pop of the previous frame's DEAD list hands out, `GPUParticles.Simulate` ages them
#      and integrates the forces, `GPUParticles.Compact` appends the survivors to the alive list AND increments
#      the indirect argument's `instanceCount`, and `GPUParticles.Draw` is ONE `DrawIndexedIndirect` over the
#      resulting instance range. The dead / alive lists are PARITY double-buffered, which is the smallest
#      schedule in which no dispatch ever resets a counter another thread of the same dispatch appends to.
#      The Vulkan 1.1 / Mobile track (where the RHI documents `DrawIndexedIndirect` as a no-op stub) runs the
#      deterministic host mirror of the same three passes and draws the identical sprites through ONE
#      `DrawIndexed` -- real rasterization on both tiers, one API.
#
#   2. **The turbulence is `curl(psi)`, not a random walk.** A vector potential is central-differenced with the
#      SAME step the divergence test uses, so `div(curl(psi))` cancels pairwise and the velocity field is
#      strictly divergence-free: petals and fireflies swirl in real vortices instead of clumping. The plan's
#      `|div v| < 1e-3` gate grades `ComputeCurlDivergenceCpu`.
#
#   3. **Collision is a signed DISTANCE, not a screen-space depth test.** The caller hands in a `VoxelSDF`
#      L1 `R32_UInt` / L2 `R8_UNorm` pair as two bare `FRHITextureHandle`s plus a plain CPU callback; the
#      shader reuses the header-only `KVoxelSdfGlsl` sampler, central-differences the SAME field for the
#      normal, pushes the particle out to the surface and reflects with `Restitution` + friction. A particle
#      behind the camera collides correctly, and with `VoxelSDF.dll` absent the `GroundPlaneY` fallback keeps
#      the whole mechanism usable.
#
#   4. **Two soft billboard blends from ONE source.** Additive (`One / One`, HDR magic dust / fireflies) and
#      AlphaBlend (`SrcAlpha / OneMinusSrcAlpha`, petals / water mist) are built from one fragment stage with
#      a `#define`; both fade against the opaque scene through the exact Reverse-Z linear depth
#      `near * far / (z * (far - near) + near)` and test with `ERHICompareOp::Greater`.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS GPUParticles.dll`):
#   INTERFACE_DEPS  Math               (`Public/GPUParticles/IGPUParticles.h` names `FVec2`/`FVec3`/`FMat4`)
#                   RHI.Interfaces      (`FRHITextureHandle` / `IRHICommandList`: header-only, so `RHI.dll` is
#                                        reached at RUN time through `Maho::GetRHI()`, never at link time)
#                   VoxelSDF.Interfaces (HEADER-ONLY: the public `KVoxelSdfGlsl` snippet and the brick
#                                        constants. `VoxelSDF.lib` is never linked and `GPUParticles.dll`
#                                        imports nothing from `VoxelSDF.dll` -- the volume arrives as two bare
#                                        handles plus a plain function pointer)
#   PRIVATE_DEPS    Render.Interfaces   (`IRenderService` as the GLSL -> SPIR-V bridge, in Private only)
#                   Log.Interfaces      (the log macros resolve through the service registry)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# Independence red line: this target names NO `VolumetricCloud` / `Atmosphere` / `PostProcess` / `Terrain` /
# `Water` / `Foliage` / `VirtualTexture` / `NanoMesh` / `GPUDriven` / `SurfaceCache` / `Projects/*` symbol and
# its sources include no such header. A consumer links only the header-only `GPUParticles.Interfaces` target
# and resolves `GetGPUParticles()` at run time, so the whole mechanism disappears from the process when this
# DLL is not installed.
#
# `Math` / `RHI` / `Render` / `VoxelSDF` are all configured BEFORE this directory (`Plugins/CMakeLists.txt` ->
# `add_subdirectory(GameEngine)` is the LAST entry), so naming their header-only `.Interfaces` targets here is
# a forward reference the configure order already satisfies.
maho_add_plugin(
	NAME GPUParticles
	TYPE Runtime
	HEADERS
		Public/GPUParticles/IGPUParticles.h
		Private/GPUParticlesMath.h
		Private/GPUParticlesShaders.h
	SOURCES
		Private/GPUParticlesModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
		VoxelSDF.Interfaces
	PRIVATE_DEPS
		Render.Interfaces
		Log.Interfaces
)
