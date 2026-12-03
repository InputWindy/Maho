# Anonymous CPU PROCEDURAL 2D-TEXTURE plugin (`PCGTex2D.dll`): the four-channel ground mask, a seamless
# ground detail + slope-normal pair, the anti-aliased road-marking overlay, the 4x2 smoke/fire flipbook,
# the 4x2 additive FX atlas, the 4x2 bullet-decal atlas (Albedo + ORM + Normal), a weathered stencil-sign
# generator with a built-in 5x7 font, and the 256x256 white-noise tile.
#
# Zero third-party: there is no stb_image / FreeImage / libpng / OpenCV / FreeType include path and no
# such source anywhere in this target, so its PE import table cannot gain an image or font DLL even by
# accident. The only headers it needs are `Math` (the value vectors in the descriptors) and the
# header-only `Log.Interfaces` (the log macros resolve through the service registry, so they cost zero
# link dependency).
#
# Zero render dependency: the public ABI is the pure `IPCGTex2D.h` value header and the product is a CPU
# RGBA8 buffer (`FPCGImage2D`). Nothing below this plugin ever sees an `IRHI` handle, so a CLI / server /
# headless process bakes the whole texture set with no device at all.
#
# `Engine/Core/` and `Engine/Runtime/` are untouched by this slice, and `Projects/DefaultGame/` is never
# included.
maho_add_plugin(
	NAME PCGTex2D
	TYPE Runtime
	HEADERS
		Public/PCGTex2D/IPCGTex2D.h
	SOURCES
		Private/PCGTex2DInternal.h
		Private/PCGTex2DModule.cpp
		Private/PCGTex2DParticle.cpp
		Private/PCGTex2DSign.cpp
	INTERFACE_DEPS
		Math
	PRIVATE_DEPS
		Log.Interfaces
)