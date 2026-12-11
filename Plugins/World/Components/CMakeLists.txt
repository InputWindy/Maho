# Pure header-only plugin: the standard game-side ECS components.
#
# `World.dll` must stay 100% generic (zero business components), so these structs live OUTSIDE it.
# There is no DLL here at all: `Components` is an INTERFACE target (include paths only), which is
# what lets `World.dll` / `SceneMirror.dll` / the samples use them while importing no plugin .lib.
#
# `RHI.Interfaces` is an include-path-only dependency (never `RHI.lib`): `FMeshRenderComponent` carries
# an optional `FRHITextureHandle` albedo map, and a handle is a plain 8-byte value -- which is exactly
# why the component stays trivially copyable and `Components` still imports no plugin DLL.
#
# `Asset.Interfaces` is the same kind of dependency, and it is what makes a scene file PERSISTENT: the
# component carries `FAssetGuid MeshAssetGuid` / `FAssetGuid AlbedoAssetGuid` (16 plain bytes each) so a
# `.mscene` can name a real asset instead of a device-side `MeshId` / texture handle. Both are values, so
# the `static_assert(std::is_trivially_copyable_v<FMeshRenderComponent>)` still holds.
#
# `Physics.Interfaces` is the SAME kind of dependency and exists for ONE reason (plan §12.1):
# `FCharacterControllerComponent` embeds `FCharacterMovementState` / `FCharacterMovementConfig` BY VALUE,
# because the character's locomotion state has exactly one authority (`IPhysics.h`) and a second copy of
# those fields inside this plugin is precisely the "two sources of truth" defect the character wave
# forbids. Those two structs are pure values (`FVec3` + floats + enums), so the component stays
# trivially copyable and `Components` still imports no plugin DLL: this is an include path, never
# `Physics.lib`.
maho_add_interface_plugin(
	NAME Components
	NO_CORE
	HEADERS
		Public/Components/StandardComponents.h
	DEPS
		Math
		RHI.Interfaces
		Asset.Interfaces
		Physics.Interfaces
)