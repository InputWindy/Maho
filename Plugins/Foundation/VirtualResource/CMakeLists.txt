maho_add_interface_plugin(
	NAME VirtualResource
	HEADERS
		Public/VirtualResource/ImmutableResourceStore.h
		Public/VirtualResource/VirtualResource.h
		Public/VirtualResource/VirtualResourceFormat.h
		Public/VirtualResource/VirtualResourceCache.h
	DEPS BinaryData Asset.Interfaces VFS.Interfaces
)
