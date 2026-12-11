
// The decal stage binds the SAME `FGPUDrivenEnvironmentBlock` the opaque stage does, into the slot right
// after the decal shadow block: `GD_DECAL_CSM_SHADOW` decides `1` vs `0`, exactly like
// `GPUDrivenEnvironmentBinding()` does for the draw pass. `GD_UBO_BINDING` is the macro the GENERATED
// block declaration spells (`Detail::KEnvBlockGlsl`, spliced by `BuildDecalFragmentSource`); aliasing it
// here is what lets ONE generated text serve both stages without either hard-coding a slot.
//
// It lives in this COMMON literal because only the fragment stage declares the block: a decal vertex run
// appends the same text and simply never expands the macro.
#ifdef GD_DECAL_CSM_SHADOW
#define GD_DECAL_ENV_BINDING 1
#else
#define GD_DECAL_ENV_BINDING 0
#endif
#ifndef GD_UBO_BINDING
#define GD_UBO_BINDING GD_DECAL_ENV_BINDING
#endif

struct DecalGpu
{
  mat4 WorldToLocal;
  mat4 LocalToWorld;
  vec4 HalfExtentSort;   // xyz = half extents (Maho local, z = the projection DEPTH), w = sort order
  vec4 BaseColor;        // rgba tint
  vec4 UvRect;           // xy = the sprite-sheet cell's offset, zw = its scale (negative == mirrored)
  uvec4 Meta;            // x = bindless albedo slot, y = flags (bit 0 sRGB, bit 1 UE BLEND_Modulate), zw reserved
  vec4 OpacityMisc;      // x = the authored `OpacityLevel` strength multiplier, yzw reserved
};

layout(set = 0, binding = 12) readonly buffer DecalTable { DecalGpu uDecals[]; };
#ifdef GD_DECAL_LOCAL_LIGHTS
// Set 0 storage slot 1 (`binding = 13`): the SAME 64 B clustered light record the opaque draw shades with
// (`FClusteredLightGpu`). Declared ONLY by the `GD_DECAL_LOCAL_LIGHTS` variant, because a declared-but-unbound
// descriptor is a validation error and binding one into an undeclared slot is another.
//
// WHY a decal needs it at all: an oil stain / safety marking / floor line inside a hall is lit by the ceiling
// lamps, not by the sun. Shading it with `sun x cascade shadow + hemisphere` alone made every indoor decal a
// near-black smudge -- which reads as "the decals are still missing" even once the projection is correct.
//
// The emitter radius is the AUTHOR's, read from the record's own `Meta.w` -- exactly the word the opaque arm
// (`GDLocalLightRadiance`) and the culling kernel read, so a decal on the floor and the floor around it can
// never disagree about how bright the same lamp is. There is deliberately no engine-side luminaire size here:
// `Meta.w == 0` is a true point light, and the falloff is `1 / (d^2 + 1)` (`CapsuleLightIntegrate.ush:28`,
// `Capsule.DistBiasSqr = 1` at `DeferredLightingCommon.ush:320`) -- the radius only widens the TERMINATOR
// (`:65-70`), it never enters the denominator.
struct DecalLight
{
  vec4  WorldPositionInvRadius;
  vec4  ColorFalloff;
  vec4  DirectionCosOuter;
  uvec4 Meta;
};
layout(set = 0, binding = 13) readonly buffer DecalLights { DecalLight uDecalLights[]; };
#endif

// GENERATED: `Shaders/Blocks/DecalPush.block` (128 B, `mat4 InvViewProj` + `mat4 ViewProj`) -- the ONE
// declaration both decal stages append this literal for, spliced by `BuildDecalVertexSource` and
// `BuildDecalFragmentSource`. 128 B is exactly Vulkan's guaranteed push-constant floor.
//@MAHO_UBO_BLOCK@
