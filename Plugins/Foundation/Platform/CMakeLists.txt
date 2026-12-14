maho_add_plugin(
	NAME Platform
	TYPE Runtime
	HEADERS
		Public/Platform/IPlatform.h
		Public/Platform/SimulationInput.h
	SOURCES
		Private/PlatformModule.cpp
	PRIVATE_DEPS
		Log.Interfaces
)

if(WIN32)
	target_link_libraries(Platform PRIVATE user32 shell32)
endif()
