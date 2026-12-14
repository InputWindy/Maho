# Pure ECS MECHANISM plugin (`ECS.dll`): the multi-instance archetype data container.
#
# ABSOLUTE dependency red line (verified with `dumpbin /DEPENDENTS`):
#   - the ONLY dependency is `Log.Interfaces` (a header-only include path, no .lib);
#   - zero `Math` / `SceneMirror` / `Components` / `GameWorld` / `Asset` / `Render` / `Projects` -- this
#     plugin knows no business component at all, only `Maho::TypeToken<T>()`-identified `CComponent`
#     POD types, and NO world / system / phase concept either: `IECSRegistry` is a pure data container
#     and `IECSService` is its multi-instance factory;
#   - `EntityQuery.h` / `EntityCommandBuffer.h` are pure inline C++20 headers: including them links
#     nothing, which is what keeps `ECS.dll`'s PE import table down to MahoCore + CRT/KERNEL32.
maho_add_plugin(
	NAME ECS
	TYPE Runtime
	HEADERS
		Public/ECS/EntityPublication.h
		Public/ECS/EntityActiveSet.h
		Public/ECS/EntityActiveGroup.h
		Private/ChangeJournal.h
		Public/ECS/IECS.h
		Public/ECS/EntityQuery.h
		Public/ECS/EntityGrouping.h
		Public/ECS/EntityColumns.h
		Public/ECS/EntityBatches.h
		Public/ECS/ColumnKernel.h
		Public/ECS/EntityCommandBuffer.h
		Public/ECS/OrderedEntityCommands.h
		Private/ArchetypeStorage.h
		Private/EntityGeneration.h
	SOURCES
		Private/ArchetypeStorage.cpp
		Private/ECSModule.cpp
	PRIVATE_DEPS
		Log.Interfaces
)
