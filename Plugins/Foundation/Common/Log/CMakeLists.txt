maho_add_plugin(
	NAME Log
	TYPE Runtime
	HEADERS
		Public/Log/ILog.h
	SOURCES
		Private/LogModule.cpp
	PRIVATE_DEPS
		Paths.Interfaces
		Config.Interfaces
)