/// @file
/// @brief The `SceneRenderer` plugin's TWO forward-mesh program ids, plus the generated GPU parameter
///        blocks their CPU mirrors are pinned against.
///
/// ## The stages are BAKED, not assembled here
///
/// `cmake/MahoOfflineShaderPack.py` compiles `Private/Shaders/KMeshFeatureVertexShader.glsl` and
/// `Private/Shaders/KMeshFeatureFragmentShader.glsl` offline (once per build, for Vulkan11 and Vulkan12):
/// it splices `MeshSceneUniform.generated.h` into the vertex stage's first marker and
/// `MeshObjectPush.generated.h` into its second one, splices the scene block into the fragment stage, and
/// files the two SPIR-V blobs in `ShaderLibrary.bin` under the ids below.
///
/// `SceneRendererModule.cpp` therefore ACQUIRES them:
///
///     IShaderProgramLibrary::AcquireProgramForDevice(
///         FProgramId::FromLiteral("SceneRenderer.Mesh.Vertex" | ".Fragment"),
///         EShaderStageType::Vertex | .Fragment, /*Defines=*/{}, Spirv)
///
/// The plugin owns no GLSL text, no assembler call and no `#version` line; a build whose library lacks one
/// of these ids is a REFUSAL with the library's own diagnostic, which is the honest failure for a shipped
/// build that has no compiler at all.
///
/// ## The generated blocks
///
/// `maho_generate_ubo_layout(TARGET SceneRenderer BLOCKS ...)` (called from this plugin's `CMakeLists.txt`)
/// turns each `Private/Shaders/Blocks/<Name>.block` into `GeneratedUboLayout/<Name>.generated.h` in the
/// BUILD tree, holding -- from ONE layout pass per block (std140 for the uniform block, std430 for the push
/// range):
///
///   K<Prefix>BlockBytes      the whole block; for the push range this IS `Desc.PushConstantBytes`
///   K<Prefix>Set / Binding   the descriptor slot, because the `.block` spells it as a number
///   K<Prefix>Offset_<Field>  per-field byte offset  } the same numbers the generated GLSL carries
///   K<Prefix>Span_<Field>    per-field byte span    } as `layout(offset = N)`
///   K<Prefix>BlockGlsl       the GLSL declaration itself
///
/// `SceneRendererInternal.h` pins its `FSceneUniform` / `FObjectPushConstants` records against those
/// numbers with `offsetof` asserts, so a reordering on EITHER side is a build failure in the translation
/// unit that uploads the block rather than a silently shifted GPU buffer.
///
/// The include sits INSIDE the namespace that owns those records: a generated header carries no `#include`
/// of its own (a standard header pulled in there would be a namespace-pollution bug), which is why
/// `<cstdint>` above must precede it.
#pragma once

#include <cstdint>

namespace Maho::SceneRendererDetail
{
#include "MeshSceneUniform.generated.h"
#include "MeshObjectPush.generated.h"
} // namespace Maho::SceneRendererDetail

namespace Maho::SceneRendererShaders
{

/// @brief The forward-mesh VERTEX stage: object transform + scene view-projection, world normal / tangent
///        / colour forwarded.
///
/// The four `in` locations are the `FLocalVertexFactory::Default` contract, 1:1 and in this exact order --
/// position 0, normal 1, uv0 2, tangent 3 -- because the factory derives the pipeline's attributes from
/// `GetVertexAttributeLocation`.
inline constexpr const char* KMeshVertexProgramId = "SceneRenderer.Mesh.Vertex";

/// @brief The forward-mesh FRAGMENT stage: the lit model, modulated by an optional albedo texture.
///
/// `uAlbedoMap` lives at `set = 0, binding = KMaxUniformBindings (4) + 0`, the Set 0 convention
/// `FRHIGraphicsPipelineDesc::SampledTextureBindingCount` + `IRHICommandList::BindSampledTexture` use.
/// Every draw binds SOMETHING there: a primitive without a texture gets the feature's 1x1 white texture,
/// so `Albedo == 1`.
inline constexpr const char* KMeshFragmentProgramId = "SceneRenderer.Mesh.Fragment";

} // namespace Maho::SceneRendererShaders
