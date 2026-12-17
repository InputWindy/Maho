# Pure value types and deterministic encoding, shared by offline producers and readers.
maho_add_interface_plugin(
	NAME BinaryData
	NO_CORE
	HEADERS
		Public/BinaryData/BitStream.h
		Public/BinaryData/ByteStream.h
		Public/BinaryData/Checked.h
		Public/BinaryData/ContentHash.h
		Public/BinaryData/DerivedKey.h
		Public/BinaryData/Morton.h
)
