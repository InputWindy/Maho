maho_add_plugin(
	NAME Config
	TYPE Runtime
	HEADERS
		Public/Config/IConfig.h
	SOURCES
		Private/ConfigModule.cpp
	PRIVATE_DEPS
		Paths.Interfaces
		VFS.Interfaces
)