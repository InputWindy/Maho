/// Local Point/Spot VSM translation unit. The graph/pipeline implementation is
/// header-only next to the persistent cache so FDirectLighting can own it.
#include "VsmLocalLight.h"

namespace Maho::GpuScene::Detail::Direct
{
static_assert(KVsmLocalMaxLights==16 && KVsmLocalMaxFaces==64 && KVsmLocalMipLevels==4);
} // namespace Maho::GpuScene::Detail::Direct
