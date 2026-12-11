# Anonymous gameplay-tag plugin (`GameplayTags.dll`): hierarchical dot-path tags, parent-chain matching,
# ordered containers, declarative `FGameplayTagQuery` evaluation and a byte-exact `.mtags` JSON round trip.
#
# Zero third-party and zero cross-plugin link: the identity is an FNV-1a 64-bit hash computed in this
# target, the JSON reader / writer is ~200 lines of `std::string_view` scanning, and the ONLY dependency
# is the header-only `Log.Interfaces` include path (the log macros resolve through the service registry,
# so they cost no link dependency). `Engine/Core/` and `Engine/Runtime/` are untouched by this slice:
# everything lives behind the pure `IGameplayTagService` header.
#
# `Math` is deliberately NOT named: a tag is a 64-bit identity plus a string, never a vector.
maho_add_plugin(
	NAME GameplayTags
	TYPE Runtime
	HEADERS
		Public/GameplayTags/IGameplayTags.h
	SOURCES
		Private/GameplayTagsModule.cpp
	PRIVATE_DEPS
		Log.Interfaces
)
