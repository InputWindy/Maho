maho_add_plugin(
	NAME SandboxPlugin
	TYPE Runtime
	NO_INTERFACE_TARGET
	SOURCES
		Private/SandboxPlugin.cpp
)

target_include_directories(SandboxPlugin PRIVATE
	"${CMAKE_SOURCE_DIR}/Samples/SandboxInterfaces/Public"
)