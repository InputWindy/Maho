
/// @brief The per-page raster command, `VkDrawIndexedIndirectCommand` verbatim (5 dwords, 20 B).
///
/// `IRHI.h` pins the C++ side (`FRHIDrawIndexedIndirectCommand`, `sizeof == 20`), and UE addresses the same
/// five words as `INDIRECT_ARGS_NUM_WORDS = 5`
/// (`Engine/Source/Runtime/Renderer/Public/InstanceCulling/InstanceCullingContext.h:94`).
struct VsmDrawIndexedCommand
{
  uint IndexCount;
  uint InstanceCount;
  uint FirstIndex;
  int  VertexOffset;
  uint FirstInstance;
};

/// @brief The reserved per-page caster range (O6's data source; all zero until O6 lands).
struct VsmCasterRangePerPage
{
  uint FirstIndex;
  uint IndexCount;
  int  VertexOffset;
  uint Reserved;
};

/// @brief This fragment deliberately declares NO page-clip arithmetic: it comes from `KVsmCoreGlsl`.
///
/// It used to hold a local `VsmGetPageClipLevelDim` and a local `mat4 VsmMakePageClipFromUv(uint, uint, uint)`
/// — the same signature as the functions `KVsmCoreGlsl` now publishes, so concatenating both (which every
/// kernel below does) was a GLSL `redefinition` at pipeline-compile time. They are DELETED, not renamed: the
/// page clip matrix has exactly ONE definition per language, `Maho::VsmMakePageClipFromUvForMip` in
/// `Public/VirtualShadowMap/VsmMath.h` and its element-for-element GLSL twin `VsmMakePageClipFromUv` in
/// `Public/VirtualShadowMap/VsmShaders.h` (`KVsmCoreGlsl`), and this file only CALLS it.
