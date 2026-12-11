/// @file
/// @brief Private seam between `SkeletalWorldBridge.cpp` (which owns the implementation) and
///        `SkeletalRuntimeModule.cpp` (which owns the service registration and the module lifecycle).
///
/// Why a private header instead of a declaration in the public interface: the bridge's CONSTRUCTION is
/// the module's business, not a caller's. A host must reach it through
/// `Maho::GetSkeletalWorldBridge()`, exactly like every other Maho service; nothing outside this DLL
/// may create, replace or destroy the instance. The factory therefore lives in `Private/`, which the
/// plugin's own `maho_add_plugin` include path exposes to its translation units only.
#pragma once

namespace Maho
{

class ISkeletalWorldBridge;

/// @brief Creates the one bridge instance this module owns.
/// @return A heap-owned instance (deleted by the module that called this) -- never `nullptr`.
[[nodiscard]] ISkeletalWorldBridge* CreateSkeletalWorldBridgeInternal();

} // namespace Maho