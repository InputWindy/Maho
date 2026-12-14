# Pure header-only plugin: the standard game-side ECS components.
#
# `ECS.dll` must stay 100% generic (zero business components), so these structs live OUTSIDE it.
# There is no DLL here at all: `Components` is an INTERFACE target (include paths only), which is
# what lets `ECS.dll` / `SceneMirror.dll` / the samples use them while importing no plugin .lib.
#
# `RHI.Interfaces` is an include-path-only dependency (never `RHI.lib`): `FMeshRenderComponent` carries
# an optional `FRHITextureHandle` albedo / normal / ORM / emissive / ramp map, and a handle is a plain
# 8-byte value -- which is exactly why the component stays trivially copyable and `Components` still
# imports no plugin DLL.
#
# `Asset.Interfaces` is the same class of dependency, and it is what makes a scene file PERSISTENT: the
# component carries `FAssetGuid MeshAssetGuid` / `FAssetGuid AlbedoAssetGuid` (16 plain bytes each) so a
# `.mscene` can name a real asset instead of a device-side `MeshId` / texture handle. Both are values, so
# the `static_assert(std::is_trivially_copyable_v<FMeshRenderComponent>)` still holds.
#
# There is deliberately NO `Physics.Interfaces` entry (and no character-controller component): the
# capsule character root was decomposed together with the physics plugin, so this vocabulary is exactly
# `FTransformComponent` / `FVelocityComponent` / `FNameComponent` / `FMeshRenderComponent` /
# `FCameraComponent` / `FLightComponent` -- pure values with zero gameplay-domain dependency.
maho_add_interface_plugin(
	NAME Components
	NO_CORE
	HEADERS
		Public/Components/StandardComponents.h
	DEPS
		Math
		RHI.Interfaces
		Asset.Interfaces
)
