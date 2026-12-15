# The public view carries read-only ECS columns. Only the module needs the active world.
maho_add_plugin(
	NAME SceneMirror
	TYPE Runtime
	HEADERS
		Public/SceneMirror/ISceneMirror.h
	SOURCES
		Private/SceneMirrorModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
		ECS.Interfaces
		Components
	PRIVATE_DEPS
		GameWorld.Interfaces
		Log.Interfaces
)
