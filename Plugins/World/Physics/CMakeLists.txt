# Anonymous light-physics plugin (`Physics.dll`): static AABBs + static triangle meshes (per-mesh
# Triangle BVH2) + exact raycast / line of sight + capsule slide + the Wave B character controller +
# the Wave 1B Chaos-grade narrow phase (GJK / EPA / multi-point manifolds / TOI sweeps / channels /
# triggers / materials / deterministic rigid bodies).
#
# Zero third-party: there is no Bullet / PhysX / Jolt / analytic-BVH include path and no such source
# anywhere in this target, so its PE import table cannot gain a physics DLL even by accident. The only
# headers it needs are `Math` (value vectors) and the header-only `Log.Interfaces` (the log macros
# resolve through the service registry, so they cost zero link dependency). The triangle BVH, the
# Möller-Trumbore ray test, the Ericson closest-point narrow phase, the GJK / EPA kernel and the
# sequential-impulse solver are all written inside this target (Private/), so `SpatialAccel` is not
# even needed as an include path.
#
# `Engine/Core/` and `Engine/Runtime/` are untouched by this slice: everything lives behind the pure
# `IPhysicsService` header, whose Wave B / Wave 1A / Wave 1B capabilities are APPENDED virtual slots
# (the seven legacy slots keep their exact order and signatures, so every pre-existing caller stays
# binary compatible).
#
# `Private/PhysicsNarrowPhase.{h,cpp}` holds the PURE geometry half (support functions, GJK, EPA, the
# clipping manifold builder and the closed-form mass properties): no lock, no world, no allocation, so
# it can be read as a standalone convex kernel. `Private/PhysicsModule.cpp` holds the stateful service
# (tables, grids, locks, the rigid-body step).
maho_add_plugin(
	NAME Physics
	TYPE Runtime
	HEADERS
		Public/Physics/IPhysics.h
		Private/PhysicsNarrowPhase.h
	SOURCES
		Private/PhysicsModule.cpp
		Private/PhysicsNarrowPhase.cpp
	INTERFACE_DEPS
		Math
	PRIVATE_DEPS
		Log.Interfaces
)
