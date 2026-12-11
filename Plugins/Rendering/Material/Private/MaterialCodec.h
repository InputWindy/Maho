/// @file
/// @brief The `.mmat` / `.mmatlayer` / `.mmatinst` codec: reflection registration plus JSON / Binary round trips
///        through the OPTIONAL `IArchiveService`.
///
/// The plugin registers every IR type with `IReflectRegistry` at startup (and unregisters them in reverse
/// order at shutdown), which is what makes a material file self-describing: the archive hub writes one
/// `{name, type, size, value}` record per field and reads it back by name, so a `.mmat` written by an older
/// build still loads after a field is added (the new field keeps its default) or removed (the stale field is
/// skipped). No codegen, no UHT, no third-party serializer.
///
/// The codec itself is deliberately thin: it converts `EMaterialCodecFormat` into the archive's own enum and
/// forwards. When `Archive.dll` is absent every call returns `false` with an error message instead of
/// crashing — a cook process that only needs analysis never installs it.
#pragma once

#include <Material/MaterialIR.h>
#include <Material/MaterialTypes.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Maho
{
class IArchiveService;
class IReflectRegistry;
}

namespace Maho::MaterialDetail
{

/// @brief Publishes every material IR type into the reflection table.
/// @param Registry May be `nullptr` (the plugin then runs without the reflect hub).
/// @return How many types were actually registered.
std::size_t RegisterMaterialReflection(IReflectRegistry* Registry);

/// @brief Withdraws every type the previous call published, in REVERSE order (the table's contract).
void UnregisterMaterialReflection(IReflectRegistry* Registry);

/// @brief `true` when `Archive` is available and the three asset types are registered.
[[nodiscard]] bool IsArchiveUsable(const IArchiveService* Archive);

// ── The three asset round trips (JSON and Binary share one implementation) ──────────────────────
[[nodiscard]] bool SerializeMaterial(const IArchiveService* Archive, const FMaterialAsset& Asset,
	EMaterialCodecFormat Format, std::vector<std::byte>& OutBytes);
[[nodiscard]] bool DeserializeMaterial(const IArchiveService* Archive, FMaterialAsset& OutAsset,
	EMaterialCodecFormat Format, std::span<const std::byte> Bytes);

[[nodiscard]] bool SerializeLayer(const IArchiveService* Archive, const FMaterialLayerAsset& Asset,
	EMaterialCodecFormat Format, std::vector<std::byte>& OutBytes);
[[nodiscard]] bool DeserializeLayer(const IArchiveService* Archive, FMaterialLayerAsset& OutAsset,
	EMaterialCodecFormat Format, std::span<const std::byte> Bytes);

[[nodiscard]] bool SerializeInstance(const IArchiveService* Archive,
	const FMaterialInstanceAsset& Asset, EMaterialCodecFormat Format, std::vector<std::byte>& OutBytes);
[[nodiscard]] bool DeserializeInstance(const IArchiveService* Archive, FMaterialInstanceAsset& OutAsset,
	EMaterialCodecFormat Format, std::span<const std::byte> Bytes);

/// @brief The virtual-path suffix of one asset type (`.mmat` / `.mmatlayer` / `.mmatinst`).
[[nodiscard]] const char* GetMaterialExtension(std::uint32_t TypeSelector) noexcept;

} // namespace Maho::MaterialDetail
