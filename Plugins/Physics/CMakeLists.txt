# Anonymous light-physics plugin (`Physics.dll`): static AABBs + raycast + LOS + capsule slide.
#
# Zero third-party: there is no Bullet / PhysX / Jolt include path and no such source anywhere in this
# target, so its PE import table cannot gain a physics DLL even by accident. The only headers it needs
# are `Math` (value vectors) and the header-only `Log.Interfaces` (the log macros resolve through the
# service registry, so they cost zero link dependency).
#
# `Engine/Core/` and `Engine/Runtime/` are untouched by this slice: everything lives behind the pure
# `IPhysicsService` header.
maho_add_plugin(
	NAME Physics
	TYPE Runtime
	HEADERS
		Public/Physics/IPhysics.h
	SOURCES
		Private/PhysicsModule.cpp
	INTERFACE_DEPS
		Math
	PRIVATE_DEPS
		Log.Interfaces
)