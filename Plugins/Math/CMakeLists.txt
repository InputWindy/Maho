# Pure header-only math plugin: no DLL, no MahoCore coupling at all.
maho_add_interface_plugin(
	NAME Math
	NO_CORE
	HEADERS
		Public/Math/IMath.h
)