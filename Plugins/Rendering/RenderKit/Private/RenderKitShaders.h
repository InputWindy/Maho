/// @file
/// @brief The RenderKit's TWO HDR-resolve GPU programs, by ID, plus the ONE generated `std140` block they
///        and their CPU mirror share.
///
/// ## What this header owns (and what it deliberately does not)
///
/// The stages are NOT GLSL text any more. `cmake/MahoOfflineShaderPack.py` compiles
/// `Private/Shaders/KHdrResolve*.glsl` offline (once per build, for both Vulkan11 and Vulkan12), splices
/// the generated `HdrResolveBlock` declaration into the fragment stage at its `//@MAHO_UBO_BLOCK@`
/// position, and files the two SPIR-V blobs in `ShaderLibrary.bin` under the program ids below. The
/// module therefore ACQUIRES the stages:
///
///     IShaderProgramLibrary::AcquireProgramForDevice(
///         FProgramId::FromLiteral("RenderKit.HdrResolve.Vertex" | ".Fragment"),
///         EShaderStageType::Vertex | .Fragment, /*Defines=*/{}, Spirv)
///
/// which is the same door `Material` uses for its fallback proxy. Consequences, all of them intended:
///   - a shipped build contains no GLSL, no `shaderc` and no `#version` text for this pass;
///   - a program id and a baked library entry that disagree is a REFUSAL with the library's own
///     diagnostic instead of a runtime compile error;
///   - the byte-level assembly (`#version` first, tone curves once, the block at its marker) happens in
///     ONE place -- the offline packer -- so the C++ side cannot reorder it.
///
/// ## The generated block
///
/// `maho_generate_ubo_layout` (cmake/MahoUboLayout.cmake, called from this plugin's `CMakeLists.txt`)
/// turns `Private/Shaders/Blocks/HdrResolve.block` into `GeneratedUboLayout/HdrResolve.generated.h` in
/// the BUILD tree, holding:
///
///   KHdrResolveBlockBytes      the whole block (176 B)
///   KHdrResolveSet / Binding   the descriptor slot, because the `.block` spells both as numbers
///   KHdrResolveOffset_<Field>  per-field byte offset  } the same numbers the generated GLSL carries
///   KHdrResolveSpan_<Field>    per-field byte span    } as `layout(offset = N)`
///   KHdrResolveBlockGlsl       the GLSL declaration itself
///
/// `FHdrResolveUniforms` (`Private/RenderKitModule.cpp`) pins every one of those numbers against the
/// compiler's own `offsetof`, so a reordering on EITHER side is a build failure rather than a silently
/// shifted HDR resolve. The include sits INSIDE the namespace that owns those constants: a generated
/// header carries no `#include` of its own (a standard header pulled in there would be a
/// namespace-pollution bug), which is why `<cstdint>` above must precede it.
#pragma once

#include <cstdint>

namespace Maho::RenderKit
{

namespace RenderKitDetail
{
#include "HdrResolve.generated.h"
} // namespace RenderKitDetail

/// @brief The program ids the offline packer files the two stages under.
///
/// These strings must match `cmake/MahoOfflineShaderPack.py`'s program list EXACTLY (it is the only
/// writer of the catalog): a rename on one side without the other is a `ResolveMisses` counter and a
/// refused pipeline, never a silently different shader.
namespace RenderKitShaders
{

/// @brief The full-screen triangle: no vertex buffer, no attribute, three vertices covering the viewport.
inline constexpr const char* KHdrResolveVertexProgramId = "RenderKit.HdrResolve.Vertex";

/// @brief The tone-mapped (or, on a measurement frame, neutrally encoded) resolve.
inline constexpr const char* KHdrResolveFragmentProgramId = "RenderKit.HdrResolve.Fragment";

} // namespace RenderKitShaders

} // namespace Maho::RenderKit
