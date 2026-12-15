maho_add_plugin(
	NAME PhysicsPhysX
	TYPE Runtime
	NO_INTERFACE_TARGET
	SOURCES Private/PhysicsModule.cpp
	PRIVATE_DEPS Physics.Interfaces
)

include(Private/PhysXSDK.cmake)
maho_link_physx_sdk(PhysicsPhysX)
