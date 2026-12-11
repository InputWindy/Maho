# Anonymous lightweight-ability plugin (`Ability.dll`): attributed entities + owned 64-bit tags +
# GameplayEffect modifiers + GameplayAbility activation gating + a drained cue queue.
#
# Zero cross-plugin link dependency: a gameplay tag crosses the interface as a plain `std::uint64_t`
# value, so this target links NO tag provider `.lib` (the tag table, its hierarchy and its prefix
# matching belong to the `GameplayTags` mechanism, probed at run time through its own service). The only
# headers it needs are `Math` (value vectors) and the header-only `Log.Interfaces`, whose macros resolve
# through the service registry and therefore cost zero link dependency.
#
# `Engine/Core/` and `Engine/Runtime/` are untouched by this slice: everything lives behind the pure
# `IAbilityService` header, and `dumpbin /DEPENDENTS Ability.dll` stays MahoCore + KERNEL32 + MSVC CRT.
maho_add_plugin(
	NAME Ability
	TYPE Runtime
	HEADERS
		Public/Ability/IAbility.h
	SOURCES
		Private/AbilityModule.cpp
	INTERFACE_DEPS
		Math
	PRIVATE_DEPS
		Log.Interfaces
)
