maho_add_plugin(
	NAME MahoCore
	TYPE Runtime
	NO_CORE
	NO_INTERFACE_TARGET
	HEADERS
		Public/Core/MahoCore.h
		Public/Core/Base/Export.h
		Public/Core/Base/Fatal.h
		Public/Core/Base/TypeList.h
		Public/Core/Base/TypeToken.h
		Public/Core/Base/UniqueFunction.h
		Public/Core/Memory/Memory.h
		Public/Core/Memory/FrameArena.h
		Public/Core/Memory/PoolAllocator.h
		Public/Core/Module/Assembly.h
		Public/Core/Module/ServiceRegistry.h
		Public/Core/Module/Module.h
		Public/Core/Task/WorkerPool.h
		Public/Core/Task/ThreadedServer.h
		Public/Core/Task/TaskHandle.h
		Public/Core/Task/TaskGraph.h
		Public/Core/Task/TaskTrace.h
		Public/Core/Task/Access.h
		Public/Core/Task/AccessLedger.h
		Public/Core/Task/EventChannel.h
		Public/Core/Task/TaskBuffer.h
		Public/Core/Task/TaskBuilder.h
		Public/Core/Task/TaskSystem.h
	SOURCES
		Private/Base/Fatal.cpp
		Private/Base/TypeToken.cpp
		Private/Memory/Memory.cpp
		Private/Memory/FrameArena.cpp
		Private/Memory/PoolAllocator.cpp
		Private/Module/Assembly.cpp
		Private/Module/ServiceRegistry.cpp
		Private/Module/Module.cpp
		Private/Task/WorkerPool.cpp
		Private/Task/ThreadedServer.cpp
		Private/Task/TaskGraph.cpp
		Private/Task/TaskTrace.cpp
		Private/Task/AccessLedger.cpp
)

# `Private/Memory/GlobalNewOverride.cpp` is NOT listed above on purpose: `maho_add_plugin()` attaches it
# to every non-STATIC target automatically (`maho_attach_global_new`, see cmake/MahoPlugin.cmake), and
# listing it twice in one target would compile two definitions of `operator new` into `MahoCore.dll`
# (`LNK2005`). MahoCore is the module that OWNS `FMemory`, so it must carry the override like everyone
# else: its own `new`/`delete` calls go through the same heap as its consumers'.